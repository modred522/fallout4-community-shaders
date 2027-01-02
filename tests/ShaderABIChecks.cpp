#include "ShaderABIChecks.h"

#include "../features/Atmosphere/src/AtmosphereConstants.h"
#include "../features/LightLimitFix/src/LightData.h"
#include "../features/PostProcessing/src/PostProcessingConstants.h"
#include "../features/TerrainBlending/src/TerrainBlendingSettings.h"
#include "../features/Translucency/src/TranslucencyDraw.h"
#include "../features/VanillaPBR/src/PbrMaterialRegistry.h"
#include "../features/VanillaPBR/src/ShaderDefines.h"
#include "../features/WaterEffects/src/WaterEffectsConstants.h"
#include "../features/WetnessEffects/src/WetnessEffectsConstants.h"
#include "Render/DirectionalShadowLightData.h"
#include "Render/ForwardDraw.h"
#include "Render/SharedDataLayout.h"
#include "Render/SubstrateSlots.h"
#include "ScreenSpaceReflectionsConstants.h"
#include "ShaderTestCache.h"
#include "SubsurfaceScatteringConstants.h"
#include "Utils/ShaderSamplerBindings.h"
#include "VBAOConstants.h"

#include <algorithm>
#include <array>
#include <climits>
#include <cstddef>
#include <d3d11shader.h>
#include <d3dcompiler.h>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace
{
	// A test-only shader; it compiles against the staged tree but is never staged.
	const std::filesystem::path& ProbeShader()
	{
		static const auto path = std::filesystem::path(FO4CS_TEST_SHADER_DIR) / "SharedDataProbe.hlsl";
		return path;
	}

	struct ABIField
	{
		const char* name;
		std::size_t offset, size;
	};

#define ABI(type, member) \
	ABIField { #member, offsetof(type, member), sizeof(type::member) }
// A member whose HLSL name differs from the C++ one.
#define ABI_AS(type, member, name) \
	ABIField { name, offsetof(type, member), sizeof(type::member) }

	std::string CheckStructLayout(ID3D11ShaderReflectionType* a_type, std::span<const ABIField> a_fields)
	{
		D3D11_SHADER_TYPE_DESC desc{};
		if (FAILED(a_type->GetDesc(&desc)) || desc.Members != a_fields.size())
			return "struct member count mismatch";
		for (UINT index = 0; index < desc.Members; ++index) {
			const auto* name = a_type->GetMemberTypeName(index);
			const auto expected = std::ranges::find_if(a_fields, [&](const auto& a_field) { return std::string_view(name) == a_field.name; });
			D3D11_SHADER_TYPE_DESC member{};
			if (expected == a_fields.end() || FAILED(a_type->GetMemberTypeByIndex(index)->GetDesc(&member)))
				return std::string(name) + ": missing struct member";
			const UINT element = member.Class == D3D_SVC_MATRIX_ROWS    ? 16 * member.Rows :
			                     member.Class == D3D_SVC_MATRIX_COLUMNS ? 16 * member.Columns :
			                                                              4 * member.Rows * member.Columns;
			// HLSL array elements each start a register; only the last is unpadded.
			const UINT size = member.Elements ? 16 * (member.Elements - 1) + element : element;
			if (member.Offset != expected->offset || size != expected->size)
				return std::string(name) + ": struct offset/size mismatch";
		}
		return {};
	}

	std::string CheckSubstrateBlocks(ID3D11ShaderReflection* a_reflection)
	{
		using namespace cs::render;
		// The local alias checks each descriptor against the real C++ member.
#define F(Field) ABI(T, Field)
#define FIELDS(Type, ...) [] { using T = Type; return std::array{ __VA_ARGS__ }; }()
		const auto grass = FIELDS(GrassLightingSettings, F(Glossiness), F(SpecularStrength), F(SubsurfaceScatteringAmount), F(OverrideComplexGrassSettings),
			F(BasicGrassBrightness), F(ComplexGrassThreshold), F(MidLODBrightness), F(FarLODBrightness),
			F(PBRWrappedLightingAmount), F(SubsurfaceBalance), F(CanopyOcclusion), F(ClumpShading));
		const auto material = FIELDS(CPMSettings, F(EnableComplexMaterial), F(EnableParallax), F(EnableTerrainParallax), F(EnableHeightBlending),
			F(EnableShadows), F(EnableParallaxWarpingFix), F(pad0));
		const auto cube = FIELDS(CubemapCreatorSettings, F(Enabled), F(pad0), F(CubemapColor));
		const auto terrain = FIELDS(TerraOccSettings, F(EnableTerrainShadow), F(Scale), F(ZRange), F(Offset), F(ZBlur), F(pad0));
		const auto lights = FIELDS(LightLimitFixSettings, F(EnableLightsVisualisation), F(LightsVisualisationMode), F(pad0), F(ClusterSize),
			F(EnableLocalShadows), F(LocalShadowSamples), F(LocalShadowFilterRadius), F(LocalShadowTexelSize));
		const auto wetness = FIELDS(WetnessEffectsSettings, F(OcclusionViewProj), F(Time), F(Raining), F(Wetness), F(PuddleWetness), F(EnableWetnessEffects),
			F(MaxRainWetness), F(MaxPuddleWetness), F(MaxShoreWetness), F(ShoreRange), F(PuddleRadius), F(PuddleMaxAngle), F(PuddleMinWetness),
			F(MinRainWetness), F(SkinWetness), F(WeatherTransitionSpeed), F(EnableRaindropFx), F(EnableSplashes), F(EnableRipples), F(EnableVanillaRipples),
			F(RaindropFxRange), F(RaindropGridSizeRcp), F(RaindropIntervalRcp), F(RaindropChance), F(SplashesLifetime), F(SplashesStrength),
			F(SplashesMinRadius), F(SplashesMaxRadius), F(RippleStrength), F(RippleRadius), F(RippleBreadth), F(RippleLifetimeRcp), F(WallRainDensity),
			F(WallRainDropSize), F(WallRainSpeed), F(WallRainLayering), F(WallRainNormalStrength), F(WallRainWetness), F(WallRainDarkening),
			F(EnableWallRain), F(WallRainTrailLength));
		const auto sky = FIELDS(SkylightingSettings, F(OcclusionViewProj), F(ZenithViewProj), F(OcclusionSHBasis4Pi), F(PosOffset), F(ArrayOrigin),
			F(ValidMargin), F(ZenithOffset), F(ZenithValid), F(MinDiffuseVisibility), F(MinSpecularVisibility), F(AccumulateOcclusion), F(pad0));
		const auto cloud = FIELDS(CloudShadowsSettings, F(Opacity), F(pad0));
		const auto lod = FIELDS(LODBlendingSettings, F(LODTerrainBrightness), F(LODObjectBrightness), F(LODObjectSnowBrightness),
			F(DisableTerrainVertexColors), F(LODTerrainGamma), F(LODObjectGamma), F(LODObjectSnowGamma), F(pad0));
		const auto hair = FIELDS(HairSpecularSettings, F(Enabled), F(HairGlossiness), F(SpecularMult), F(DiffuseMult), F(EnableTangentShift),
			F(PrimaryTangentShift), F(SecondaryTangentShift), F(HairSaturation), F(SpecularIndirectMult), F(DiffuseIndirectMult), F(BaseColorMult),
			F(Transmission), F(EnableSelfShadow), F(SelfShadowStrength), F(SelfShadowExponent), F(SelfShadowScale), F(HairMode), F(pad));
		const auto variation = FIELDS(TerrainVariationSettings, F(enableLODTerrainTilingFix), F(enableMeshSupport), F(pad));
		const auto ibl = FIELDS(IBLSettings, F(EnableIBL), F(PreserveFogLuminance), F(UseStaticIBL), F(DALCAmount), F(EnvIBLScale), F(SkyIBLScale),
			F(EnvIBLSaturation), F(SkyIBLSaturation), F(FogAmount), F(DALCMode), F(EnableReflectionFallback), F(ReflectionFallbackDistance),
			F(ENBSkyFalloff), F(pad0), F(pad1), F(pad2));
		const auto translucency = FIELDS(ExtendedTranslucencySettings, F(MaterialModel), F(Reduction), F(Softness), F(Strength));
		const auto linear = FIELDS(LinearLightingSettings, F(isMainOrLoadingMenu), F(diffuseGamma), F(directionalLightMult), F(pointLightMult),
			F(ambientMult), F(glowmapMult), F(effectLightingMult), F(membraneEffectMult), F(bloodEffectMult), F(projectedEffectMult),
			F(deferredEffectMult), F(otherEffectMult), F(particleEffectMult), F(lightSpriteEffectMult), F(fireEffectMult), F(fireEffectCurve),
			F(diffuseCurve), F(diffuseWhiteReflectance), F(pad));
		const auto enb = FIELDS(ENBSettings, F(Enable), F(ColorPow), F(LightSpriteIntensity), F(FireIntensity), F(FireCurve), F(pad0),
			F(CloudsCurve), F(CloudsDesaturation), F(CloudsEdgeIntensity), F(CloudsEdgeMoonMultiplier),
			F(EnableProceduralSun), F(ProceduralSunDiskCos), F(ProceduralSunDiskRadiance), F(ProceduralSunEdgeSoftness),
			F(ProceduralSunHaloCos), F(ProceduralSunHaloIntensity), F(UseProceduralGradientWeights), F(ProceduralGradientWeightCurve),
			F(LightSpriteCurve), F(ProceduralSunHaloFalloff), F(ProceduralSunRadianceLimit), F(pad1), F(ParticleIntensity), F(ParticleLightingInfluence), F(ParticleAmbientInfluence), F(ParticlePointLightingInfluence),
			F(EnableVolumetricRays), F(VolumetricRaysIntensity), F(VolumetricRaysDensity), F(VolumetricRaysSkyColorAmount), F(VolumetricRaysDesaturation), F(VolumetricRaysColorFilter),
			F(EnableCloudsScattering), F(SkyScatteringIntensity), F(SkyScatteringShadowAmount), F(SkyScatteringAmount), F(SkyScatteringColor),
			F(SkyScatteringDustDarkening), F(SkyScatteringDustTint), F(SkyScatteringDustVolume), F(SkyScatteringSunDirection), F(SkyScatteringSunVisibility),
			F(SkyScatteringHorizonRange), F(SkyScatteringAtmosphereThickness), F(SkyScatteringAirGlowIntensity), F(SkyScatteringAirGlowRange),
			F(SkyScatteringSunGlowIntensity), F(SkyScatteringSunGlowRange), F(SkyScatteringMoonGlowAmount), F(SkyScatteringMoonGlowRange),
			F(SkyScatteringSunIntensity), F(CloudsLightingSunIntensity), F(CloudsLightingMoonIntensity), F(EnableCloudsLightingFromMoon),
			F(CalculateCloudsEdgeFromScattering), F(CloudsLightingDesaturation), F(CloudsLightingForwardScattering), F(CloudsLightingDensity),
			F(CloudsColorFilter), F(CloudsIntensity), F(CloudsVertexAlphaBoost), F(CloudsEdgeClamp), F(CloudsEdgeFadePower), F(SunBillboardTan),
			F(MasserBillboardTan), F(SecundaBillboardTan), F(SkyScaleMultiplier), F(SkyScatteringPad0), F(EnableWater), F(WaterWavesAmplitude), F(WaterMuddiness),
			F(WaterSunLightingMultiplier), F(WaterSunSpecularMultiplier), F(WaterFresnelMin), F(WaterFresnelMax), F(WaterFresnelMultiplier),
			F(WaterReflectionAmount), F(WaterPad0), F(WaterPad1), F(WaterPad2), F(StarsCurve), F(StarsIntensity), F(MoonCurve),
			F(EnableAnimatedStars), F(StarsAnimationTime), F(StarsAnimationDensity), F(StarsAnimationIntensity), F(AuroraIntensity),
			F(AuroraCurve), F(FixBlackCrush), F(NightSkyPad0), F(VolumetricFogColorFilter), F(VolumetricFogIntensity), F(VolumetricFogCurve),
			F(VolumetricFogOpacity), F(VolumetricFogShadowAmount), F(VolumetricFogEnableLighting), F(VolumetricRaysSkyColor),
			F(VolumetricFogEnableShadows), F(VolumetricRaysSampleCount), F(GameVolumetricRaysDisableDithering), F(GameVolumetricRaysPad0),
			F(GameVolumetricRaysLightScale), F(GameVolumetricRaysCustomContribution), F(GameVolumetricRaysCustomColor), F(GameVolumetricRaysPad1));
		const auto blending = FIELDS(TerrainBlendingSettings, F(Enabled), F(_padding));
		const auto fog = FIELDS(ExponentialHeightFogSettings, F(enabled), F(useDynamicCubemaps), F(startDistance), F(fogHeight), F(fogHeightFalloff),
			F(fogDensity), F(fogHeight2), F(fogHeightFalloff2), F(fogDensity2), F(directionalInscatteringMultiplier), F(directionalInscatteringAnisotropy),
			F(useSkyIBL), F(inscatteringTint), F(cubemapMipLevel),
			F(sunlightAttenuationAmount), F(respectVanillaFogFade), F(disableVanillaFog), F(fogInscatteringColor), F(originalFogColorAmount),
			F(volumetricFogEnabled), F(volumetricFogStartDistance), F(volumetricFogNearFadeInDistance), F(volumetricFogAlbedo), F(volumetricFogEmissive),
			F(volumetricDirectionalScatteringIntensity), F(volumetricSkyLightingIntensity), F(volumetricFogScatteringDistribution),
			F(volumetricFogExtinctionScale), F(volumetricLocalLightScatteringIntensity), F(volumetricFogNoiseScale), F(volumetricFogNoiseThreshold), F(pad3), F(volumetricFogNoiseVelocity), F(pad0), F(originalFogColorOverride));
		const auto pbr = FIELDS(TruePBRSettings, F(VertexAOStrength), F(EnableMicroShadows), F(MicroShadowStrength), F(pad));
		const auto skin = FIELDS(SkinData, F(skinParams), F(skinParams2), F(skinDetailParams), F(sssParams), F(fuzzParams), F(physicalParams), F(wetParams));
		const auto horizon = FIELDS(HorizonFixSettings, F(farWaterDistance), F(pad));
		const auto physSky = FIELDS(PhysSkyData, F(texDim), F(rcpTexDim), F(frameDim), F(rcpFrameDim), F(zCameraPlanet), F(sunDir),
			F(sunlightColor), F(trMix), F(masserDir), F(apLumMix), F(masserColor), F(apTrMix), F(secundaDir), F(sunDiskCos), F(secundaColor),
			F(enabled), F(pad), F(vanillaMix), F(zBottom), F(rPlanet), F(rAtmosphere), F(groundAlbedo), F(cloudShadowRemapRange),
			F(aerosolFalloff), F(aerosolPhaseG), F(aerosolScatter), F(halfResApShadow), F(aerosolAbsorption), F(rayleighFalloff),
			F(rayleighScatter), F(ozoneAltitude), F(ozoneThickness), F(ozoneAbsorption), F(enableVanillaClouds), F(cloudRelightMix),
			F(cloudOriginalMix), F(silverLiningMix), F(silverLiningSpread), F(enableVolumetricClouds), F(shadowVolumeRange),
			F(lowestCloudAltitude), F(highestCloudAltitude), F(volCloudScatter), F(volCloudUseSun), F(volCloudAbsorption),
			F(volCloudLowBottom), F(volCloudLowThickness), F(lightSkyStatics), F(skyStaticsBrightness), F(lightningPositionRadius),
			F(lightningEndPosition), F(lightningColorIntensity), F(lightningControl), F(lightningPhotometry), F(lightningPlacement),
			F(lightningChannelEmitter), F(lightningPreparationPositionRadius), F(lightningPreparationControl), F(diskAngularRadius),
			F(dirLightBodyDir), F(dirLightDiskIndex), F(dirLightDisc), F(diskBillboardScale), F(moonDiscRadiance));
		const auto atmosphere = FIELDS(ViewAtmosphereSettings, F(enabled), F(nearPixelSize), F(nearSlices), F(middlePixelSize),
			F(middleSlices), F(distantPixelSize), F(distantSlices), F(historyMissSamples), F(nearRange), F(localRange), F(historyWeight),
			F(sampleJitter), F(shadowBias), F(depthDistribution), F(lookupJitter), F(padding));
		const auto rain = FIELDS(RainRefractionSettings, F(Enable), F(MotionStretch), F(MotionTransparency), F(pad0), F(TextureBounds), F(TextureRadiusScale), F(pad1));
		const auto sun = FIELDS(ProceduralSunSettings, F(enabled), F(sunDiskCos), F(diskIntensity), F(edgeSoftness), F(haloEnabled),
			F(sunHaloCos), F(haloIntensity), F(haloFalloff), F(cloudOcclusionStrength), F(sunQuadModelRadius), F(pad0));
		const auto aurora = FIELDS(ProceduralAuroraSettings, F(FringeColor), F(BodyColor), F(CrownColor), F(Brightness), F(Time), F(RayDetail),
			F(Softness), F(FoldStrength), F(RayStrength), F(Seed), F(Enabled), F(Atmosphere), F(CurtainSize), F(CurtainCount), F(BodyDisplayColor));
#undef FIELDS
#undef F
		struct Block
		{
			UINT slot;
			const char* name;
			std::span<const ABIField> fields;
		};
		const Block blocks[]{
			{ 6, "grassLightingSettings", grass }, { 6, "extendedMaterialSettings", material },
			{ 6, "cubemapCreatorSettings", cube }, { 6, "terraOccSettings", terrain },
			{ 6, "lightLimitFixSettings", lights }, { 6, "wetnessEffectsSettings", wetness },
			{ 6, "skylightingSettings", sky }, { 6, "cloudShadowsSettings", cloud },
			{ 6, "lodBlendingSettings", lod }, { 6, "hairSpecularSettings", hair },
			{ 6, "terrainVariationSettings", variation }, { 6, "iblSettings", ibl },
			{ 6, "extendedTranslucencySettings", translucency }, { 6, "linearLightingSettings", linear },
			{ 6, "enbSettings", enb }, { 6, "terrainBlendingSettings", blending },
			{ 6, "exponentialHeightFogSettings", fog }, { 6, "truePBRSettings", pbr },
			{ 6, "skinData", skin }, { 6, "horizonFixSettings", horizon },
			{ 6, "physSkyData", physSky }, { 6, "rainRefractionSettings", rain },
			{ 6, "viewAtmosphereSettings", atmosphere }, { 6, "proceduralSunSettings", sun },
			{ 6, "proceduralAuroraSettings", aurora }
		};
		D3D11_SHADER_DESC shader{};
		a_reflection->GetDesc(&shader);
		for (const auto& block : blocks) {
			bool found = false;
			for (UINT index = 0; index < shader.BoundResources && !found; ++index) {
				D3D11_SHADER_INPUT_BIND_DESC binding{};
				a_reflection->GetResourceBindingDesc(index, &binding);
				if (binding.Type != D3D_SIT_CBUFFER || binding.BindPoint != block.slot)
					continue;
				auto* buffer = a_reflection->GetConstantBufferByName(binding.Name);
				D3D11_SHADER_BUFFER_DESC desc{};
				buffer->GetDesc(&desc);
				for (UINT member = 0; member < desc.Variables; ++member) {
					auto* variable = buffer->GetVariableByIndex(member);
					D3D11_SHADER_VARIABLE_DESC value{};
					variable->GetDesc(&value);
					const auto name = std::string_view(value.Name);
					if (name != block.name && !name.ends_with(std::string("::") + block.name))
						continue;
					if (const auto error = CheckStructLayout(variable->GetType(), block.fields); !error.empty())
						return std::string(block.name) + "." + error;
					found = true;
					break;
				}
			}
			if (!found)
				return std::string(block.name) + ": missing ABI block";
		}
		return {};
	}
	struct ConstantBufferABI
	{
		const char* name;
		UINT slot;
		std::size_t size;
		std::span<const ABIField> fields;
		const char* structField = nullptr;
		std::span<const ABIField> structLayout{};
	};
	std::string CheckConstantBuffer(ID3D11ShaderReflection* a_reflection, const ConstantBufferABI& a_buffer)
	{
		D3D11_SHADER_INPUT_BIND_DESC binding{};
		D3D11_SHADER_DESC shaderDesc{};
		a_reflection->GetDesc(&shaderDesc);
		bool found = false;
		for (UINT index = 0; index < shaderDesc.BoundResources; ++index) {
			a_reflection->GetResourceBindingDesc(index, &binding);
			if (binding.Type == D3D_SIT_CBUFFER && binding.BindPoint == a_buffer.slot) {
				found = true;
				break;
			}
		}
		if (!found)
			return std::string(a_buffer.name) + ": ABI slot mismatch";
		auto* cb = a_reflection->GetConstantBufferByName(binding.Name);
		D3D11_SHADER_BUFFER_DESC desc{};
		if (FAILED(cb->GetDesc(&desc)) || desc.Size != a_buffer.size || desc.Variables != a_buffer.fields.size())
			return std::string(a_buffer.name) + ": ABI buffer size/member count mismatch";
		for (UINT index = 0; index < desc.Variables; ++index) {
			auto* member = cb->GetVariableByIndex(index);
			D3D11_SHADER_VARIABLE_DESC variable{};
			if (FAILED(member->GetDesc(&variable)))
				return "ABI member reflection failed";
			const auto name = std::string_view(variable.Name);
			const auto field = std::ranges::find_if(a_buffer.fields, [&](const auto& a_field) {
				return name == a_field.name || name.ends_with(std::string("::") + a_field.name);
			});
			if (field == a_buffer.fields.end() || variable.StartOffset != field->offset || variable.Size != field->size)
				return std::string(a_buffer.name) + "." + variable.Name + ": ABI offset/size mismatch";
			if (a_buffer.structField && std::string_view(field->name) == a_buffer.structField) {
				if (const auto layout = CheckStructLayout(member->GetType(), a_buffer.structLayout); !layout.empty())
					return std::string(a_buffer.name) + "." + a_buffer.structField + ": " + layout;
			}
		}
		return {};
	}
	std::string VerifySubstrateABI(const std::filesystem::path& a_root)
	{
		using namespace cs::render;
		const ABIField frame[]{
			ABI(FrameDataCB, CameraView), ABI(FrameDataCB, CameraProj), ABI(FrameDataCB, CameraViewProj),
			ABI(FrameDataCB, CameraViewProjUnjittered), ABI(FrameDataCB, CameraPreviousViewProjUnjittered),
			ABI(FrameDataCB, CameraProjUnjittered), ABI(FrameDataCB, CameraProjUnjitteredInverse),
			ABI(FrameDataCB, CameraViewInverse), ABI(FrameDataCB, CameraViewProjInverse), ABI(FrameDataCB, CameraProjInverse),
			ABI(FrameDataCB, CameraPosAdjust), ABI(FrameDataCB, CameraPreviousPosAdjust), ABI(FrameDataCB, FrameParams),
			ABI(FrameDataCB, DynamicResolutionParams1), ABI(FrameDataCB, DynamicResolutionParams2)
		};
		const ABIField shared[]{
			ABI(SharedDataCB, WaterData), ABI(SharedDataCB, DirLightDirection), ABI(SharedDataCB, DirLightColor),
			ABI(SharedDataCB, SunDirection), ABI(SharedDataCB, SunColor), ABI(SharedDataCB, MasserDirection),
			ABI(SharedDataCB, MasserColor), ABI(SharedDataCB, SecundaDirection), ABI(SharedDataCB, SecundaColor),
			ABI(SharedDataCB, CameraData), ABI(SharedDataCB, BufferDim), ABI(SharedDataCB, Timer),
			ABI(SharedDataCB, FrameCount), ABI(SharedDataCB, FrameCountAlwaysActive), ABI(SharedDataCB, InInterior),
			ABI(SharedDataCB, HasDirectionalShadows), ABI(SharedDataCB, InMapMenu), ABI(SharedDataCB, HideSky),
			ABI(SharedDataCB, MipBias), ABI(SharedDataCB, WaterSystemHeight),
			ABI(SharedDataCB, PostWaterComposite), ABI(SharedDataCB, ResetHistory), ABI(SharedDataCB, TonemapOwner),
			ABI(SharedDataCB, AmbientSHR), ABI(SharedDataCB, AmbientSHG), ABI(SharedDataCB, AmbientSHB), ABI(SharedDataCB, HDRData),
			ABI(SharedDataCB, PreExposure), ABI(SharedDataCB, RcpPreExposure), ABI(SharedDataCB, PreviousPreExposure),
			ABI(SharedDataCB, PreExposureHistoryRatio)
		};
		const ABIField feature[]{
			ABI(SharedFeatureDataCB, grassLightingSettings), ABI(SharedFeatureDataCB, extendedMaterialSettings),
			ABI(SharedFeatureDataCB, cubemapCreatorSettings), ABI(SharedFeatureDataCB, terraOccSettings),
			ABI(SharedFeatureDataCB, lightLimitFixSettings), ABI(SharedFeatureDataCB, wetnessEffectsSettings),
			ABI(SharedFeatureDataCB, skylightingSettings), ABI(SharedFeatureDataCB, cloudShadowsSettings),
			ABI(SharedFeatureDataCB, lodBlendingSettings), ABI(SharedFeatureDataCB, hairSpecularSettings),
			ABI(SharedFeatureDataCB, terrainVariationSettings), ABI(SharedFeatureDataCB, iblSettings),
			ABI(SharedFeatureDataCB, extendedTranslucencySettings), ABI(SharedFeatureDataCB, linearLightingSettings),
			ABI(SharedFeatureDataCB, enbSettings), ABI(SharedFeatureDataCB, terrainBlendingSettings),
			ABI(SharedFeatureDataCB, exponentialHeightFogSettings), ABI(SharedFeatureDataCB, truePBRSettings),
			ABI(SharedFeatureDataCB, skinData), ABI(SharedFeatureDataCB, horizonFixSettings),
			ABI(SharedFeatureDataCB, physSkyData), ABI(SharedFeatureDataCB, rainRefractionSettings),
			ABI(SharedFeatureDataCB, viewAtmosphereSettings), ABI(SharedFeatureDataCB, proceduralSunSettings),
			ABI(SharedFeatureDataCB, proceduralAuroraSettings)
		};
		const ABIField fo4[]{
			ABI(FO4SharedDataCB, DebugOwner), ABI(FO4SharedDataCB, DebugMode),
			ABI(FO4SharedDataCB, EnabledSSR),
			ABI(FO4SharedDataCB, DeltaTime), ABI(FO4SharedDataCB, DebugParams),
			ABI(FO4SharedDataCB, VanillaPBREnable), ABI(FO4SharedDataCB, VanillaPBREnableGGX),
			ABI(FO4SharedDataCB, VanillaPBRRoughnessMultiplier), ABI(FO4SharedDataCB, VanillaPBRSpecularRoughnessBlend),
			ABI(FO4SharedDataCB, VanillaPBRBaseF0Multiplier), ABI(FO4SharedDataCB, VanillaPBRMinF0),
			ABI(FO4SharedDataCB, VanillaPBRSplitScreen), ABI(FO4SharedDataCB, VanillaPBRSplitPosition),
			ABI(FO4SharedDataCB, VanillaPBREnableEyeSpecialHandling), ABI(FO4SharedDataCB, VanillaPBRSplitMode),
			ABI(FO4SharedDataCB, VanillaPBRLiveEnvironment), ABI(FO4SharedDataCB, EnabledScreenSpaceReflections),
			ABI(FO4SharedDataCB, SkinParams0), ABI(FO4SharedDataCB, SkinParams1),
			ABI(FO4SharedDataCB, SkinParams2), ABI(FO4SharedDataCB, SkinParams3),
			ABI(FO4SharedDataCB, SkinParams4), ABI(FO4SharedDataCB, SkinParams5), ABI(FO4SharedDataCB, SkinParams6), ABI(FO4SharedDataCB, SkinParams7), ABI(FO4SharedDataCB, SkinParams8), ABI(FO4SharedDataCB, SkinParams9), ABI(FO4SharedDataCB, SkinParams10),
			ABI(FO4SharedDataCB, AtmosphereData),
			ABI(FO4SharedDataCB, WeatherLightningPos), ABI(FO4SharedDataCB, WeatherLightningLight),
			ABI(FO4SharedDataCB, WeatherWindState), ABI(FO4SharedDataCB, WeatherWetnessState),
			ABI(FO4SharedDataCB, WaterNormalMipBias), ABI(FO4SharedDataCB, ShaderFixesFlags),
			ABI(FO4SharedDataCB, FO4Reserved1), ABI(FO4SharedDataCB, WaterEffectsFlags),
			ABI(FO4SharedDataCB, WaterCellOceanMask), ABI(FO4SharedDataCB, WaterCameraSubmersionM),
			ABI(FO4SharedDataCB, WaterOpenSeaFetch), ABI(FO4SharedDataCB, WaterReserved1),
			ABI(FO4SharedDataCB, WaterHydroOriginAndExtent), ABI(FO4SharedDataCB, WaterWeatherState),
			ABI(FO4SharedDataCB, WaterRippleOriginAndInvSize),
			ABI(FO4SharedDataCB, EnabledPhysicalShadows), ABI(FO4SharedDataCB, PhysicalShadowsReserved0),
			ABI(FO4SharedDataCB, PhysicalShadowsReserved1), ABI(FO4SharedDataCB, PhysicalShadowsReserved2),
			ABI(FO4SharedDataCB, GIProbeOrigin), ABI(FO4SharedDataCB, GIProbeSpacingAndIntensity),
			ABI(FO4SharedDataCB, GIParams), ABI(FO4SharedDataCB, GIInteriorParams),
			ABI(FO4SharedDataCB, GIVoxelC0OriginAndSize), ABI(FO4SharedDataCB, GIVoxelC1OriginAndSize),
			ABI(FO4SharedDataCB, FoliageParams0), ABI(FO4SharedDataCB, FoliageParams1),
			ABI(FO4SharedDataCB, FoliageBendOrigin), ABI(FO4SharedDataCB, FoliageBendParams),
			ABI(FO4SharedDataCB, FoliageWindOrigin), ABI(FO4SharedDataCB, FoliageWindParams0),
			ABI(FO4SharedDataCB, FoliageWindParams1),
			ABI(FO4SharedDataCB, PBRParams0), ABI(FO4SharedDataCB, PBRParams1),
			ABI(FO4SharedDataCB, DistantTerrainMacroBounds), ABI(FO4SharedDataCB, RTParams0),
			ABI(FO4SharedDataCB, EnabledDynamicCubemaps), ABI(FO4SharedDataCB, EnabledWaterEffects),
			ABI(FO4SharedDataCB, EnabledTerrainVariation), ABI(FO4SharedDataCB, EnabledSkylighting),
			ABI(FO4SharedDataCB, EnabledScreenSpaceGI), ABI(FO4SharedDataCB, EnabledUnifiedWater),
			ABI(FO4SharedDataCB, EnabledScreenSpaceShadows), ABI(FO4SharedDataCB, FO4Reserved0),
			ABI(FO4SharedDataCB, DirectionalAmbient), ABI(FO4SharedDataCB, EnabledLODBlending),
			ABI(FO4SharedDataCB, EnabledLightLimitFix), ABI(FO4SharedDataCB, EnabledMotionVectorFixes),
			ABI(FO4SharedDataCB, EnabledWetnessEffects), ABI(FO4SharedDataCB, SunDiscDirection),
			ABI(FO4SharedDataCB, SunGlareColor)
		};
		const ConstantBufferABI buffers[]{
			{ "PerFrame", 4, sizeof(FrameDataCB), frame }, { "SharedData", 5, sizeof(SharedDataCB), shared },
			{ "FeatureData", 6, sizeof(SharedFeatureDataCB), feature }, { "FO4SharedData", 7, sizeof(FO4SharedDataCB), fo4 }
		};
		std::string error;
		auto blob = cs::shader_test::CompileToBlob(ProbeShader(),
			{ { "FO4CS_SUBSTRATE", "1" } }, "ps_5_0", &error, a_root);
		if (!blob)
			return error;
		Microsoft::WRL::ComPtr<ID3D11ShaderReflection> reflection;
		if (FAILED(D3DReflect(blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(reflection.GetAddressOf()))))
			return "ABI reflection failed";
		for (const auto& buffer : buffers) {
			if (const auto mismatch = CheckConstantBuffer(reflection.Get(), buffer); !mismatch.empty())
				return mismatch;
		}
		for (const char* slot : { "b4", "b7" }) {
			if (cs::shader_test::CompileToBlob(ProbeShader(),
					{ { "FO4CS_SUBSTRATE", "1" }, { "ABI_SLOT_COLLISION", slot } }, "ps_5_0", &error, a_root))
				return std::string("ABI collision accepted at ") + slot;
			if (error.find("slot collision") == std::string::npos && error.find("overlap") == std::string::npos && error.find("cbuffer bank") == std::string::npos)
				return "ABI collision failed for an unrelated reason: " + error;
		}
		return CheckSubstrateBlocks(reflection.Get());
	}
	std::string VerifySSGIABI(const std::filesystem::path& a_root)
	{
		std::string error;
		using VBAO = cs::features::ssgi::VBAOConstants;
		const ABIField vbaoFields[]{
			ABI(VBAO, RenderAndHalfDim), ABI(VBAO, WorkDimAndFlags), ABI(VBAO, InvRenderAndWorkDim),
			ABI(VBAO, RadiusThicknessPowerBent), ABI(VBAO, SampleTemporalFade), ABI(VBAO, DisocclusionParams)
		};
		auto vbaoBlob = cs::shader_test::CompileToBlob(a_root / "FO4/ScreenSpaceGI/VBAO.hlsl",
			{ { "FO4CS_SUBSTRATE", "1" }, { "CS_VBAO_TRACE", "1" } },
			"cs_5_0", &error, a_root, "CS_VBAOTrace");
		if (!vbaoBlob)
			return "VBAOCB compile failed: " + error;
		Microsoft::WRL::ComPtr<ID3D11ShaderReflection> vbaoRefl;
		if (FAILED(D3DReflect(vbaoBlob->GetBufferPointer(), vbaoBlob->GetBufferSize(), IID_PPV_ARGS(vbaoRefl.GetAddressOf()))))
			return "VBAOCB ABI reflection failed";
		const ConstantBufferABI vbaoCB{ "VBAOCB", 0, sizeof(VBAO), vbaoFields };
		if (auto err = CheckConstantBuffer(vbaoRefl.Get(), vbaoCB); !err.empty())
			return err;
		return {};
	}
	std::string VerifySubsurfaceScatteringABI(const std::filesystem::path& a_root)
	{
		using Constants = cs::features::subsurface_scattering::Constants;
		const ABIField fields[]{
			ABI(Constants, Kernels), ABI(Constants, BaseProfile), ABI(Constants, HumanProfile), ABI(Constants, SSSS_FOVY),
			ABI(Constants, BurleySamples), ABI(Constants, ScatterMode), ABI(Constants, pad),
			ABI(Constants, MeanFreePathBase), ABI(Constants, MeanFreePathHuman), ABI(Constants, DispatchOrigin)
		};
		std::string error;
		auto blob = cs::shader_test::CompileToBlob(a_root / "FO4/SubsurfaceScattering/SeparableSSSCS.hlsl",
			{ { "BURLEY", "1" } }, "cs_5_0", &error, a_root);
		if (!blob)
			return error;
		Microsoft::WRL::ComPtr<ID3D11ShaderReflection> reflection;
		if (FAILED(D3DReflect(blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(reflection.GetAddressOf()))))
			return "Subsurface Scattering ABI reflection failed";
		D3D11_SHADER_INPUT_BIND_DESC binding{};
		if (FAILED(reflection->GetResourceBindingDescByName("PerFrameSSS", &binding)) || binding.BindPoint != 1)
			return "PerFrameSSS: ABI slot mismatch";
		auto* cb = reflection->GetConstantBufferByName("PerFrameSSS");
		D3D11_SHADER_BUFFER_DESC desc{};
		if (FAILED(cb->GetDesc(&desc)) || desc.Size != sizeof(Constants) || desc.Variables != std::size(fields))
			return "PerFrameSSS: ABI buffer size/member count mismatch";
		for (const auto& field : fields) {
			D3D11_SHADER_VARIABLE_DESC value{};
			if (FAILED(cb->GetVariableByName(field.name)->GetDesc(&value)) || value.StartOffset != field.offset || value.Size != field.size)
				return std::string("PerFrameSSS.") + field.name + ": ABI offset/size mismatch";
		}
		return {};
	}
	std::string VerifySkylightingABI(const std::filesystem::path& a_root)
	{
		std::string error;
		auto blob = cs::shader_test::CompileToBlob(a_root / "Skylighting/UpdateProbesCS.hlsl",
			{ { "FO4CS_SUBSTRATE", "1" }, { "SKYLIGHTING_SUN_CASCADES", cs::engine::kSunCascadesDefine } }, "cs_5_0", &error, a_root);
		if (!blob)
			return error;
		Microsoft::WRL::ComPtr<ID3D11ShaderReflection> reflection;
		if (FAILED(D3DReflect(blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(reflection.GetAddressOf()))))
			return "Skylighting ABI reflection failed";
		D3D11_SHADER_INPUT_BIND_DESC binding{};
		if (FAILED(reflection->GetResourceBindingDescByName("DirectionalShadowLights", &binding)) || binding.BindPoint != 2)
			return "DirectionalShadowLights: ABI slot mismatch";
		if (binding.NumSamples != sizeof(cs::engine::DirectionalShadowLightData<cs::engine::kMaxSunCascades>))
			return "DirectionalShadowLights: ABI structure stride mismatch";
		// The host binds the zenith depth at t4 and the coverage UAV at u4.
		for (const char* name : { "srcZenithDepth", "outCoverage" }) {
			if (FAILED(reflection->GetResourceBindingDescByName(name, &binding)) || binding.BindPoint != 4)
				return std::string(name) + ": ABI slot mismatch";
		}
		return {};
	}
	Microsoft::WRL::ComPtr<ID3D11ShaderReflection> Reflect(const std::filesystem::path& a_root, const std::filesystem::path& a_path, const std::vector<std::pair<const char*, const char*>>& a_defines, const char* a_profile, std::string& a_error, Microsoft::WRL::ComPtr<ID3DBlob>* a_blob = nullptr, const char* a_entry = "main")
	{
		Microsoft::WRL::ComPtr<ID3D11ShaderReflection> reflection;
		if (auto blob = cs::shader_test::CompileToBlob(a_root / a_path, a_defines, a_profile, &a_error, a_root, a_entry);
			blob && SUCCEEDED(D3DReflect(blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(reflection.GetAddressOf())))) {
			if (a_blob)
				*a_blob = std::move(blob);
			return reflection;
		}
		if (a_error.empty())
			a_error = "reflection failed";
		a_error = a_path.generic_string() + ": " + a_error;
		return {};
	}
	// Namespace-scoped resources reflect with their qualified name.
	std::optional<D3D11_SHADER_INPUT_BIND_DESC> FindBinding(ID3D11ShaderReflection* a_reflection, std::string_view a_name)
	{
		D3D11_SHADER_DESC shader{};
		a_reflection->GetDesc(&shader);
		for (UINT i = 0; i < shader.BoundResources; ++i) {
			D3D11_SHADER_INPUT_BIND_DESC binding{};
			if (SUCCEEDED(a_reflection->GetResourceBindingDesc(i, &binding)) && std::string_view(binding.Name).ends_with(a_name))
				return binding;
		}
		return std::nullopt;
	}
	UINT BindPoint(ID3D11ShaderReflection* a_reflection, std::string_view a_name)
	{
		const auto binding = FindBinding(a_reflection, a_name);
		return binding ? binding->BindPoint : UINT_MAX;
	}
	struct StructuredBufferABI
	{
		const char* name;
		UINT slot;
		std::size_t stride;
		std::span<const ABIField> element{};
	};
	std::string CheckStructuredBuffer(ID3D11ShaderReflection* a_reflection, const StructuredBufferABI& a_buffer)
	{
		const auto binding = FindBinding(a_reflection, a_buffer.name);
		if (!binding || binding->BindPoint != a_buffer.slot)
			return std::string(a_buffer.name) + ": ABI slot mismatch";
		if (binding->NumSamples != a_buffer.stride)
			return std::string(a_buffer.name) + ": ABI structure stride mismatch";
		if (!a_buffer.element.empty()) {
			auto* element = a_reflection->GetConstantBufferByName(binding->Name)->GetVariableByName("$Element");
			if (auto layout = CheckStructLayout(element->GetType(), a_buffer.element); !layout.empty())
				return std::string(a_buffer.name) + ": " + layout;
		}
		return {};
	}
	std::string VerifyIBLABI(const std::filesystem::path& a_root)
	{
		std::string error;
		// The host binds the cube at t0 and the SH at u0.
		const auto projection = Reflect(a_root, "IBL/DiffuseIBLCS.hlsl", { { "FO4CS_SUBSTRATE", "1" } }, "cs_5_0", error);
		if (!projection)
			return error;
		if (BindPoint(projection.Get(), "EnvTexture") != 0 || BindPoint(projection.Get(), "IBLTexture") != 0 || BindPoint(projection.Get(), "LinearSampler") != 0)
			return "DiffuseIBLCS: ABI slot mismatch";
		return {};
	}
	std::string VerifySunCascadeMirrorABI(const std::filesystem::path& a_root)
	{
		std::string error;
		Microsoft::WRL::ComPtr<ID3DBlob> consumerBlob;
		const auto consumer = Reflect(a_root, ProbeShader(), { { "FO4CS_SUBSTRATE", "1" }, { "PHYSICAL_SHADOWS", "1" } }, "ps_5_0", error, &consumerBlob);
		if (!consumer)
			return error;
		if (BindPoint(consumer.Get(), "FO4SunCascadeShadow::SunCascadeMirror") != cs::render::kSunCascadeMirrorSlot ||
			BindPoint(consumer.Get(), "DirectionalShadowLights") != cs::render::kSunShadowLightsSlot)
			return "consumer: ABI slot mismatch";
		// Injection binds the host sampler only for shaders declaring it by name.
		const auto use = cs::util::ReflectShaderSamplers(consumerBlob->GetBufferPointer(), consumerBlob->GetBufferSize());
		if (!use || !use->hostLinearClamp)
			return "consumer: host sampler not detected by name and slot";
		D3D11_SHADER_INPUT_BIND_DESC lights{};
		if (FAILED(consumer->GetResourceBindingDescByName("DirectionalShadowLights", &lights)) || lights.NumSamples != sizeof(cs::engine::DirectionalShadowLightData<2>))
			return "DirectionalShadowLights: ABI structure stride mismatch";
		return {};
	}
	std::string VerifyLightLimitFixABI(const std::filesystem::path& a_root)
	{
		using cs::features::light_limit_fix::LightData;
		// HLSL names the shadow channel shadowLightIndex.
		const ABIField fields[]{
			ABI(LightData, color), ABI(LightData, fade), ABI(LightData, radius), ABI(LightData, invRadius),
			ABI(LightData, fadeZone), ABI(LightData, sizeBias), ABI(LightData, positionWS), ABI(LightData, roomFlags),
			ABI(LightData, lightFlags), ABIField{ "shadowLightIndex", offsetof(LightData, shadowMaskIndex), sizeof(LightData::shadowMaskIndex) },
			ABI(LightData, localShadowIndex), ABI(LightData, pad1)
		};
		std::string error;
		const auto tiled = Reflect(a_root, "DFTiledLighting.hlsl", { { "DFTILEDLIGHTING_VARIANT", "2" }, { "LIGHT_LIMIT_FIX", "1" }, { "CSHADER", "1" } }, "cs_5_0", error);
		if (!tiled)
			return error;
		if (const auto mismatch = CheckStructuredBuffer(tiled.Get(), { "LightLimitFixLights", 8, sizeof(LightData), fields }); !mismatch.empty())
			return mismatch;
		const auto raster = Reflect(a_root, ProbeShader(), { { "FO4CS_SUBSTRATE", "1" }, { "LIGHT_LIMIT_FIX", "1" } }, "ps_5_0", error);
		if (!raster)
			return error;
		const ABIField drawFields[]{ { "LightLimitFixLight", 0, sizeof(LightData) } };
		if (const auto mismatch = CheckConstantBuffer(raster.Get(), { "LightLimitFixDraw", 11, sizeof(LightData), drawFields, "LightLimitFixLight", fields }); !mismatch.empty())
			return mismatch;
		const auto forward = Reflect(a_root, ProbeShader(), { { "FO4CS_SUBSTRATE", "1" }, { "LIGHT_LIMIT_FIX_FORWARD", "1" } }, "ps_5_0", error);
		if (!forward)
			return error;
		if (const auto mismatch = CheckStructuredBuffer(forward.Get(), { "Cones", 34, sizeof(cs::features::light_limit_fix::ConeData) }); !mismatch.empty())
			return mismatch;
		using cs::features::light_limit_fix::StrictLightDataCB;
		const auto strict = Reflect(a_root, ProbeShader(), { { "FO4CS_SUBSTRATE", "1" }, { "LIGHT_LIMIT_FIX_STRICT", "1" } }, "ps_5_0", error);
		if (!strict)
			return error;
		const ABIField strictFields[]{ { "NumStrictLights", offsetof(StrictLightDataCB, numStrictLights), sizeof(StrictLightDataCB::numStrictLights) },
			{ "RoomIndex", offsetof(StrictLightDataCB, roomIndex), sizeof(StrictLightDataCB::roomIndex) },
			{ "ShadowBitMask", offsetof(StrictLightDataCB, shadowBitMask), sizeof(StrictLightDataCB::shadowBitMask) },
			{ "FirstPerson", offsetof(StrictLightDataCB, firstPerson), sizeof(StrictLightDataCB::firstPerson) },
			{ "WorldEyePosition", offsetof(StrictLightDataCB, worldEyePosition), sizeof(StrictLightDataCB::worldEyePosition) },
			{ "StrictLights", offsetof(StrictLightDataCB, strictLights), sizeof(StrictLightDataCB::strictLights) } };
		if (const auto mismatch = CheckConstantBuffer(strict.Get(), { "StrictLightData", 3, sizeof(StrictLightDataCB), strictFields, "StrictLights", fields }); !mismatch.empty())
			return mismatch;

		const auto descriptor = Reflect(a_root, ProbeShader(), { { "FO4CS_SUBSTRATE", "1" }, { "FORWARD_DRAW_DESCRIPTOR", "1" } }, "ps_5_0", error);
		if (!descriptor)
			return error;
		using cs::render::forward_draw::ForwardDrawCB;
		const ABIField descriptorFields[]{ ABI(ForwardDrawCB, ExtraShaderDescriptor), ABI(ForwardDrawCB, EffectRadius), ABI(ForwardDrawCB, PerShaderPad) };
		if (const auto mismatch = CheckConstantBuffer(descriptor.Get(), { "PerShader", cs::render::kForwardDrawSlot, sizeof(ForwardDrawCB), descriptorFields }); !mismatch.empty())
			return mismatch;

		using cs::features::light_limit_fix::LightBuildingCB;
		using cs::features::light_limit_fix::LightCullingCB;
		const ABIField building[]{ ABI(LightBuildingCB, LightsNear), ABI(LightBuildingCB, LightsFar),
			ABI(LightBuildingCB, pad0), ABI(LightBuildingCB, ClusterSize) };
		const ABIField culling[]{ ABI(LightCullingCB, LightCount), ABI(LightCullingCB, pad0), ABI(LightCullingCB, ClusterSize) };
		const struct
		{
			const char* file;
			std::span<const ABIField> fields;
			std::size_t size;
		} computes[]{
			{ "LightLimitFix/ClusterBuildingCS.hlsl", building, sizeof(LightBuildingCB) },
			{ "LightLimitFix/ClusterCullingCS.hlsl", culling, sizeof(LightCullingCB) }
		};
		for (const auto& compute : computes) {
			const auto reflection = Reflect(a_root, compute.file, {}, "cs_5_0", error);
			if (!reflection)
				return error;
			if (const auto mismatch = CheckConstantBuffer(reflection.Get(), { "PerFrame", 0, compute.size, compute.fields }); !mismatch.empty())
				return std::string(compute.file) + ": " + mismatch;
		}
		return {};
	}

	std::string VerifyCloudShadowsABI(const std::filesystem::path& a_root)
	{
		std::string error;
		// Volumetric clouds in Atmosphere populate t25 directly for DFLight and Water consumers.
		const auto consumer = Reflect(a_root, ProbeShader(), { { "FO4CS_SUBSTRATE", "1" }, { "CLOUD_SHADOWS", "1" } }, "ps_5_0", error);
		if (!consumer)
			return error;
		if (BindPoint(consumer.Get(), "CloudShadows::CloudShadowsTexture") != cs::render::kCloudShadowsSlot)
			return "consumer: ABI slot mismatch";
		return {};
	}
	// FO4PBR::PbrMaterialOverride, in the prepass's buffer and in a translucent draw's constants.
	std::span<const ABIField> PbrOverrideFields()
	{
		using cs::features::vanilla_pbr::PbrMaterialOverride;
		static constexpr ABIField kFields[]{
			ABI(PbrMaterialOverride, Flags), ABI(PbrMaterialOverride, ShadingModel),
			ABI(PbrMaterialOverride, RoughnessScale), ABI(PbrMaterialOverride, MetallicScale),
			ABI(PbrMaterialOverride, DielectricF0), ABI(PbrMaterialOverride, CoatStrength),
			ABI(PbrMaterialOverride, CoatRoughness), ABI(PbrMaterialOverride, AuxWeight),
			ABI(PbrMaterialOverride, AuxColor), ABI(PbrMaterialOverride, AuxRoughness),
			ABI(PbrMaterialOverride, AoStrength), ABI(PbrMaterialOverride, ParallaxScale),
			ABI(PbrMaterialOverride, Pad)
		};
		return kFields;
	}

	std::string VerifyVanillaPBRABI(const std::filesystem::path& a_root)
	{
		namespace vpbr = cs::features::vanilla_pbr;
		std::string error;
		const auto composite = Reflect(a_root, "DFComposite.hlsl", { { "FO4CS_SUBSTRATE", "1" }, { "BSDFCOMPOSITE_PS_AMBIENT_IBL_CB47_FAMILY", "1" }, { "VANILLA_PBR", "1" }, { "DYNAMIC_CUBEMAPS", "1" } }, "ps_5_0", error);
		if (!composite)
			return error;
		if (BindPoint(composite.Get(), "FO4PBR::EnvironmentGBufferTexture") != cs::render::kVanillaPbrEnvironmentSlot ||
			BindPoint(composite.Get(), "g_tIblProbeCube") != cs::render::kVanillaPbrAuthoredCubeSlot)
			return "DFComposite: ABI slot mismatch";
		const auto tiled = Reflect(a_root, "DFTiledLighting.hlsl", { { "FO4CS_SUBSTRATE", "1" }, { "DFTILEDLIGHTING_VARIANT", "1" }, { "VANILLA_PBR", "1" }, { "CSHADER", "1" } }, "cs_5_0", error);
		if (!tiled)
			return error;
		if (BindPoint(tiled.Get(), "FO4PBR::EnvironmentGBufferTexture") != cs::render::kVanillaPbrEnvironmentSlot)
			return "DFTiledLighting: ABI slot mismatch";
		// Unified PBR: verify DFPrepass L2 Sidecar JSON StructuredBuffer slot & stride (64 B).
		const auto prepass = Reflect(a_root, "DFPrepass.hlsl",
			{ { "BSDFPREPASS_PS_SOURCE", "1" }, { "FO4CS_SUBSTRATE", "1" }, { "VANILLA_PBR", "1" }, { "TEXTURE", "1" } },
			"ps_5_0", error);
		if (!prepass)
			return error;
		if (const auto mismatch = CheckStructuredBuffer(prepass.Get(),
				{ "PbrMaterialOverrides", cs::render::kPbrMaterialOverridesSlot, sizeof(vpbr::PbrMaterialOverride), PbrOverrideFields() });
			!mismatch.empty())
			return "DFPrepass PbrMaterialOverrides: " + mismatch;
		// Phase P3 + TB1: verify DFPrepass LANDSCAPE per-layer PBR CB (b11, 32 B) & TerrainBlendingDraw CB (b8, 32 B).
		const auto landPrepass = Reflect(a_root, "DFPrepass.hlsl",
			{ { "BSDFPREPASS_PS_SOURCE", "1" }, { "FO4CS_SUBSTRATE", "1" }, { "VANILLA_PBR", "1" }, { "LANDSCAPE", "1" }, { "TERRAIN_BLENDING", "1" }, { "TEXTURE", "1" } },
			"ps_5_0", error);
		if (!landPrepass)
			return error;
		{
			using vpbr::TerrainPbrLayerCB;
			const ABIField landPbrFields[]{
				ABI_AS(TerrainPbrLayerCB, LayerCodes, "TerrainPbrLayerCodes"),
				ABI_AS(TerrainPbrLayerCB, LayerHasHeight, "TerrainPbrLayerHeight")
			};
			if (const auto mismatch = CheckConstantBuffer(landPrepass.Get(),
					{ "TerrainPbrLayerDraw", cs::render::kTerrainPbrLayerSlot, sizeof(TerrainPbrLayerCB), landPbrFields });
				!mismatch.empty())
				return "DFPrepass TerrainPbrLayerDraw: " + mismatch;
		}
		{
			using cs::features::terrain_blending::ReplayDrawCB;
			const ABIField tbFields[]{
				ABI(ReplayDrawCB, TerrainBlendingPass),
				ABI(ReplayDrawCB, TerrainBlendDepthUnits),
				ABI(ReplayDrawCB, TerrainHeightContrast),
				ABI(ReplayDrawCB, TerrainContactDarkening),
				ABI(ReplayDrawCB, TerrainFadeStartUnits),
				ABI(ReplayDrawCB, TerrainFadeEndUnits),
				ABI(ReplayDrawCB, TerrainSlopeGating),
				ABI(ReplayDrawCB, TerrainBlendingPad)
			};
			if (const auto mismatch = CheckConstantBuffer(landPrepass.Get(),
					{ "TerrainBlendingDraw", cs::render::kTerrainBlendingReplaySlot, sizeof(ReplayDrawCB), tbFields });
				!mismatch.empty())
				return "DFPrepass TerrainBlendingDraw: " + mismatch;
		}
		// Merged Parallax soft-shadow slot (t66) in directional DFLight under VANILLA_PBR.
		const auto dirLight = Reflect(a_root, "DFLight.hlsl",
			{ { "BSDFLIGHT_PS_DIRSPLITS3", "1" }, { "DIRECTIONAL", "1" }, { "SHADOW", "1" }, { "DIRSPLITS", "3" }, { "SPECULAR", "1" }, { "RGBSPEC", "1" }, { "AMBIENT", "1" }, { "FO4CS_SUBSTRATE", "1" }, { "VANILLA_PBR", "1" } },
			"ps_5_0", error);
		if (!dirLight)
			return error;
		if (BindPoint(dirLight.Get(), "ExtendedMaterials::ParallaxShadowTexture") != cs::render::kParallaxShadowSlot)
			return "DFLight ParallaxShadowTexture: ABI slot mismatch";
		return {};
	}

	std::string VerifyTranslucencyABI(const std::filesystem::path& a_root)
	{
		std::string error;
		using cs::features::translucency::DrawCB;
		const auto forward = Reflect(a_root, cs::features::translucency::kForwardShader, { { "PSHADER", "1" }, { "FO4CS_SUBSTRATE", "1" }, { "FRAMEBUFFER_REGISTER", "b4" } }, "ps_5_0", error);
		if (!forward)
			return error;
		const ABIField fields[]{ ABI(DrawCB, Model), ABI(DrawCB, Flags), ABI(DrawCB, ReflectionWeight), ABI(DrawCB, FacingOpacity),
			ABI(DrawCB, TransmittanceColor), ABI(DrawCB, IndexOfRefraction),
			ABI(DrawCB, Thickness), ABI(DrawCB, Dispersion), ABI(DrawCB, MaterialAlpha), ABI(DrawCB, BackgroundLevels),
			ABI(DrawCB, Roughness), ABI(DrawCB, FilmOpacity), ABI(DrawCB, FilmRoughness), ABI(DrawCB, DrawPad), ABI(DrawCB, Sidecar) };
		if (const auto mismatch = CheckConstantBuffer(forward.Get(), { "TranslucencyDraw", cs::render::kTranslucencyDrawSlot, sizeof(DrawCB), fields, "Sidecar", PbrOverrideFields() }); !mismatch.empty())
			return mismatch;
		if (BindPoint(forward.Get(), "FO4Translucency::TranslucencyBackground") != cs::render::kTranslucencyBackgroundSlot)
			return "TranslucencyBackground: ABI slot mismatch";
		if (BindPoint(forward.Get(), "FO4Translucency::ReflectionDepth") != cs::render::kScreenSpaceReflectionsForwardSlot ||
			BindPoint(forward.Get(), "SSRConstants") != cs::render::kScreenSpaceReflectionsForwardConstantsSlot)
			return "ScreenSpaceReflections in the glass draw: ABI slot mismatch";
		return {};
	}

	// A pass's constant buffer against its C++ mirror: the slot, the size, the member count and every member's offset and
	// size, by the HLSL names.
	std::string CheckPassBuffer(const std::filesystem::path& a_file, const std::filesystem::path& a_root, const char* a_profile, const char* a_entry,
		const std::vector<std::pair<const char*, const char*>>& a_defines, const char* a_buffer, UINT a_slot, std::size_t a_size,
		std::span<const ABIField> a_fields)
	{
		std::string error;
		auto blob = cs::shader_test::CompileToBlob(a_file, a_defines, a_profile, &error, a_root, a_entry);
		if (!blob)
			return std::string(a_buffer) + ": " + error.substr(0, error.find('\n'));
		Microsoft::WRL::ComPtr<ID3D11ShaderReflection> reflection;
		if (FAILED(D3DReflect(blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(reflection.GetAddressOf()))))
			return std::string(a_buffer) + ": ABI reflection failed";
		D3D11_SHADER_INPUT_BIND_DESC binding{};
		if (FAILED(reflection->GetResourceBindingDescByName(a_buffer, &binding)) || binding.BindPoint != a_slot)
			return std::string(a_buffer) + ": ABI slot mismatch";
		auto* cb = reflection->GetConstantBufferByName(a_buffer);
		D3D11_SHADER_BUFFER_DESC desc{};
		if (FAILED(cb->GetDesc(&desc)) || desc.Size != a_size || desc.Variables != a_fields.size())
			return std::string(a_buffer) + ": ABI buffer size/member count mismatch (" + std::to_string(desc.Size) + " bytes, " +
			       std::to_string(desc.Variables) + " members in HLSL)";
		for (const auto& field : a_fields) {
			D3D11_SHADER_VARIABLE_DESC value{};
			if (FAILED(cb->GetVariableByName(field.name)->GetDesc(&value)) || value.StartOffset != field.offset || value.Size != field.size)
				return std::string(a_buffer) + "." + field.name + ": ABI offset/size mismatch";
		}
		return {};
	}

	// Sky & Atmosphere's own passes (features/Atmosphere/src/AtmosphereConstants.h).
	std::string VerifyAtmosphereABI(const std::filesystem::path& a_root)
	{
		using namespace cs::features::atmosphere;
		const ABIField lut[]{ ABI_AS(LutConstants, atmosphere, "AtmosphereData"), ABI_AS(LutConstants, lutSize, "LutSize"), ABI_AS(LutConstants, skyViewInfo, "SkyViewInfo") };
		if (auto error = CheckPassBuffer(a_root / "FO4/Atmosphere/LutCS.hlsl", a_root, "cs_5_0", "CS_SkyView", {}, "AtmosphereLut", 0, sizeof(LutConstants), lut); !error.empty())
			return error;
		const ABIField froxel[]{ ABI_AS(FroxelConstants, dims, "Dims"), ABI_AS(FroxelConstants, placement, "Placement"), ABI_AS(FroxelConstants, temporal, "Temporal"),
			ABI_AS(FroxelConstants, wind, "Wind"), ABI_AS(FroxelConstants, localLights, "LocalLights"), ABI_AS(FroxelConstants, interiorParams, "InteriorParams"),
			ABI_AS(FroxelConstants, giBrickOrigin, "GiBrickOrigin"), ABI_AS(FroxelConstants, giVoxelSizes, "GiVoxelSizes"),
			ABI_AS(FroxelConstants, hizParams, "HiZParams"), ABI_AS(FroxelConstants, hizViewport, "HiZViewport") };
		if (auto error = CheckPassBuffer(a_root / "FO4/Atmosphere/FroxelCS.hlsl", a_root, "cs_5_0", "CS_FroxelInject", { { "FO4CS_SUBSTRATE", "" } },
				"Froxel", 0, sizeof(FroxelConstants), froxel);
			!error.empty())
			return error;
		const ABIField skyFog[]{ ABI_AS(SkyFogConstants, params, "Params") };
		if (auto error = CheckPassBuffer(a_root / "FO4/Atmosphere/SkyFogCS.hlsl", a_root, "cs_5_0", "CS_SkyFogCube", {}, "SkyFogCube", 0, sizeof(SkyFogConstants), skyFog); !error.empty())
			return error;
		const ABIField noise[]{ ABI_AS(CloudNoiseConstants, params, "Params") };
		if (auto error = CheckPassBuffer(a_root / "FO4/Atmosphere/CloudNoiseCS.hlsl", a_root, "cs_5_0", "CS_CloudWeatherMap", {}, "CloudNoise", 0, sizeof(CloudNoiseConstants), noise);
			!error.empty())
			return error;
		using Trace = CloudTraceConstants;
		const ABIField trace[]{ ABI_AS(Trace, viewport, "CloudViewport"), ABI_AS(Trace, shell, "CloudShell"), ABI_AS(Trace, weather, "CloudWeather"),
			ABI_AS(Trace, wind, "CloudWind"), ABI_AS(Trace, volume, "CloudVolume"), ABI_AS(Trace, volumeShape, "CloudVolumeShape"), ABI_AS(Trace, march, "CloudMarch"), ABI_AS(Trace, camera, "CloudCamera"),
			ABI_AS(Trace, phase, "CloudPhase"), ABI_AS(Trace, lighting, "CloudLighting"), ABI_AS(Trace, shade, "CloudShade"), ABI_AS(Trace, temporal, "CloudTemporal"),
			ABI_AS(Trace, shadowMap, "CloudShadowMapView"), ABI_AS(Trace, options, "CloudOptions"), ABI_AS(Trace, sheets, "CloudSheets"),
			ABI_AS(Trace, middleGenera, "CloudMiddleGenera"), ABI_AS(Trace, highGenera, "CloudHighGenera"), ABI_AS(Trace, upperGenera, "CloudUpperGenera"), ABI_AS(Trace, iceGenera, "CloudIceGenera"),
			ABI_AS(Trace, particulateTint, "CloudParticulateTint") };
		if (auto error = CheckPassBuffer(a_root / "FO4/Atmosphere/CloudTraceCS.hlsl", a_root, "cs_5_0", "CS_CloudTrace", { { "FO4CS_SUBSTRATE", "" } }, "VolumetricClouds", 0, sizeof(Trace), trace);
			!error.empty())
			return error;
		const ABIField bsm[]{ ABI_AS(BeerShadowConstants, anchor, "BsmAnchor"), ABI_AS(BeerShadowConstants, right, "BsmRight"),
			ABI_AS(BeerShadowConstants, up, "BsmUp"), ABI_AS(BeerShadowConstants, light, "BsmLight") };
		if (auto error = CheckPassBuffer(a_root / "FO4/Atmosphere/CloudTraceCS.hlsl", a_root, "cs_5_0", "CS_BeerShadowMap", { { "FO4CS_SUBSTRATE", "" } }, "BeerShadow", 1,
				sizeof(BeerShadowConstants), bsm);
			!error.empty())
			return error;
		if (auto error = CheckPassBuffer(a_root / "FO4/Atmosphere/AerialCS.hlsl", a_root, "cs_5_0", "CS_AerialPerspectiveShafts", { { "FO4CS_SUBSTRATE", "" } }, "BeerShadow", 1,
				sizeof(BeerShadowConstants), bsm);
			!error.empty())
			return error;
		const ABIField celestial[]{ ABI_AS(CelestialSourceConstants, source, "Source"), ABI_AS(CelestialSourceConstants, sourceLight, "SourceLight"),
			ABI_AS(CelestialSourceConstants, options, "Options") };
		if (auto error = CheckPassBuffer(a_root / "FO4/Atmosphere/CelestialCS.hlsl", a_root, "cs_5_0", "CS_CelestialSources", { { "FO4CS_SUBSTRATE", "" } },
				"CelestialSources", 0, sizeof(CelestialSourceConstants), celestial);
			!error.empty())
			return error;
		const ABIField bolt[]{ ABI_AS(LightningBoltConstants, light, "BoltLight"), ABI_AS(LightningBoltConstants, anim, "BoltAnim"),
			ABI_AS(LightningBoltConstants, viewport, "BoltViewport"), ABI_AS(LightningBoltConstants, motion, "BoltMotion") };
		if (auto error = CheckPassBuffer(a_root / "FO4/Atmosphere/LightningBolt.hlsl", a_root, "vs_5_0", "VS_LightningBolt",
				{ { "FO4CS_SUBSTRATE", "1" }, { "LIGHTNING_BOLT_VS", "1" } }, "LightningBoltCB", 0, sizeof(LightningBoltConstants), bolt);
			!error.empty())
			return error;
		return CheckPassBuffer(a_root / "FO4/Atmosphere/LightningBolt.hlsl", a_root, "ps_5_0", "PS_LightningBolt",
			{ { "FO4CS_SUBSTRATE", "1" }, { "LIGHTNING_BOLT_PS", "1" } }, "LightningBoltCB", 0, sizeof(LightningBoltConstants), bolt);
	}

	// Post Processing's passes and its ISHDR tonemap (features/PostProcessing/src/PostProcessingConstants.h).
	std::string VerifyPostProcessingABI(const std::filesystem::path& a_root)
	{
		using namespace cs::features::post_processing;
		using Exposure = AutoExposureConstants;
		const ABIField exposure[]{ ABI_AS(Exposure, adaptArea, "AdaptArea"), ABI_AS(Exposure, adaptationRange, "AdaptationRange"), ABI_AS(Exposure, adaptLerp, "AdaptLerp"),
			ABI_AS(Exposure, exposureCompensation, "ExposureCompensation"), ABI_AS(Exposure, purkinjeStartEV, "PurkinjeStartEV"),
			ABI_AS(Exposure, purkinjeMaxEV, "PurkinjeMaxEV"), ABI_AS(Exposure, purkinjeStrength, "PurkinjeStrength"), ABI_AS(Exposure, exposureTarget, "ExposureTarget"),
			ABI_AS(Exposure, lowPercent, "LowPercent"), ABI_AS(Exposure, highPercent, "HighPercent"), ABI_AS(Exposure, skyWeight, "SkyWeight"),
			ABI_AS(Exposure, adaptLerpDarker, "AdaptLerpDarker"), ABI_AS(Exposure, reserved, "Reserved") };
		if (auto error = CheckPassBuffer(a_root / "FO4/PostProcessing/HistogramCS.hlsl", a_root, "cs_5_0", "CS_Histogram", {}, "AutoExposureCB", 1, sizeof(Exposure), exposure);
			!error.empty())
			return error;
		using Local = LocalExposureConstants;
		const ABIField local[]{ ABI_AS(Local, manualExposure, "ManualExposure"), ABI_AS(Local, strength, "Strength"), ABI_AS(Local, highlightContrast, "HighlightContrast"),
			ABI_AS(Local, shadowContrast, "ShadowContrast"), ABI_AS(Local, detailStrength, "DetailStrength"), ABI_AS(Local, baseBlend, "BaseBlend"),
			ABI_AS(Local, blurRadius, "BlurRadius"), ABI_AS(Local, middleGreyBias, "MiddleGreyBias"), ABI_AS(Local, highlightThreshold, "HighlightThreshold"),
			ABI_AS(Local, shadowThreshold, "ShadowThreshold"), ABI_AS(Local, highlightThresholdStrength, "HighlightThresholdStrength"),
			ABI_AS(Local, shadowThresholdStrength, "ShadowThresholdStrength"), ABI_AS(Local, inputWidth, "InputWidth"), ABI_AS(Local, inputHeight, "InputHeight"),
			ABI_AS(Local, blurredWidth, "BlurredWidth"), ABI_AS(Local, blurredHeight, "BlurredHeight"), ABI_AS(Local, logLuminanceMin, "LogLuminanceMin"),
			ABI_AS(Local, logLuminanceMax, "LogLuminanceMax"), ABI_AS(Local, padding, "Padding1") };
		if (auto error = CheckPassBuffer(a_root / "PostProcessing/LocalExposure/localexposure.cs.hlsl", a_root, "cs_5_0", "CSSetupLogLuminance", {}, "LocalExposureCB", 1,
				sizeof(Local), local);
			!error.empty())
			return error;
		const ABIField bloom[]{ ABI_AS(BloomConstants, threshold, "Threshold"), ABI_AS(BloomConstants, upsampleRadius, "UpsampleRadius"),
			ABI_AS(BloomConstants, upsampleMult, "UpsampleMult"), ABI_AS(BloomConstants, currentMipMult, "CurrentMipMult"),
			ABI_AS(BloomConstants, sourceUvScale, "SourceUvScale"), ABI_AS(BloomConstants, exposure, "Exposure"),
			ABI_AS(BloomConstants, localParams, "LocalParams") };
		if (auto error = CheckPassBuffer(a_root / "FO4/PostProcessing/BloomCS.hlsl", a_root, "cs_5_0", "CS_Prefilter", {}, "BloomCB", 1, sizeof(BloomConstants), bloom);
			!error.empty())
			return error;
		const ABIField fusion[]{ ABI_AS(ExposureFusionConstants, exposure, "Exposure"),
			ABI_AS(ExposureFusionConstants, fusionParams, "FusionParams"),
			ABI_AS(ExposureFusionConstants, sourceUvScale, "SourceUvScale") };
		if (auto error = CheckPassBuffer(a_root / "FO4/PostProcessing/ExposureFusionCS.hlsl", a_root, "cs_5_0", "CS_FusionSetup", {}, "ExposureFusionCB", 1, sizeof(ExposureFusionConstants), fusion);
			!error.empty())
			return error;
		const ABIField lensFlare[]{ ABI_AS(LensFlareConstants, dims, "Dims"), ABI_AS(LensFlareConstants, threshold, "Threshold"),
			ABI_AS(LensFlareConstants, halo, "Halo"), ABI_AS(LensFlareConstants, starburst, "Starburst"),
			ABI_AS(LensFlareConstants, anamorphic, "Anamorphic"), ABI_AS(LensFlareConstants, anamorphicTint, "AnamorphicTint"),
			ABI_AS(LensFlareConstants, passParam, "PassParam"), ABI_AS(LensFlareConstants, exposure, "Exposure"),
			ABI_AS(LensFlareConstants, extras, "Extras") };
		if (auto error = CheckPassBuffer(a_root / "FO4/PostProcessing/LensFlareCS.hlsl", a_root, "cs_5_0", "CS_FlareCompose", {}, "LensFlareCB", 1, sizeof(LensFlareConstants), lensFlare);
			!error.empty())
			return error;
		const ABIField dof[]{ ABI_AS(DepthOfFieldConstants, fullDims, "FullDims"), ABI_AS(DepthOfFieldConstants, halfDims, "HalfDims"),
			ABI_AS(DepthOfFieldConstants, tileAndAllocDims, "TileAndAllocDims"), ABI_AS(DepthOfFieldConstants, optics, "Optics"),
			ABI_AS(DepthOfFieldConstants, focus, "Focus"), ABI_AS(DepthOfFieldConstants, target, "Target"),
			ABI_AS(DepthOfFieldConstants, blur, "Blur"), ABI_AS(DepthOfFieldConstants, bokeh, "Bokeh"),
			ABI_AS(DepthOfFieldConstants, depthParams, "DepthParams"), ABI_AS(DepthOfFieldConstants, control, "Control"),
			ABI_AS(DepthOfFieldConstants, uvClamp, "UvClamp") };
		if (auto error = CheckPassBuffer(a_root / "FO4/PostProcessing/DepthOfFieldCS.hlsl", a_root, "cs_5_0", "CS_CalculateCoC", {}, "DepthOfFieldCB", 1, sizeof(DepthOfFieldConstants), dof);
			!error.empty())
			return error;
		const ABIField motionBlur[]{ ABI_AS(MotionBlurConstants, dims, "Dims"), ABI_AS(MotionBlurConstants, tileAndAllocDims, "TileAndAllocDims"),
			ABI_AS(MotionBlurConstants, params, "Params"), ABI_AS(MotionBlurConstants, depthParams, "DepthParams"),
			ABI_AS(MotionBlurConstants, control, "Control"), ABI_AS(MotionBlurConstants, depthUvClamp, "DepthUvClamp") };
		if (auto error = CheckPassBuffer(a_root / "FO4/PostProcessing/MotionBlurCS.hlsl", a_root, "cs_5_0", "CS_MotionBlur", {}, "MotionBlurCB", 1, sizeof(MotionBlurConstants), motionBlur);
			!error.empty())
			return error;
		using Color = ColorConstants;
		const ABIField color[]{ ABI(Color, asccdl), ABI(Color, liftgammagain), ABI(Color, inOutGamma), ABI(Color, oklchSaturation), ABI(Color, oklchColorMixer),
			ABI(Color, contrast), ABI(Color, pivot), ABI(Color, exposureTemperatureTint), ABI(Color, shadows), ABI(Color, midtones), ABI(Color, highlights),
			ABI(Color, shadowsHighlightsRange), ABI(Color, tonemapParams), ABI(Color, inputToWorking), ABI(Color, workingToTonemap), ABI(Color, tonemapToOutput),
			ABI(Color, workingToXYZ), ABI(Color, xyzToWorking), ABI(Color, workingWhitePoint), ABI(Color, shadowsOffset), ABI(Color, midtonesOffset),
			ABI(Color, highlightsOffset), ABI(Color, cinematic), ABI(Color, fade), ABI(Color, tint), ABI(Color, logType), ABI(Color, skipLDR), ABI(Color, skipLUT),
			ABI(Color, enableTonemap), ABI(Color, enableColorSpaceTransform), ABI(Color, enableHDR), ABI(Color, hdrPeakNits), ABI(Color, hdrPaperWhiteNits),
			ABI(Color, odrtConfig) };
		if (auto error = CheckPassBuffer(a_root / "PostProcessing/ColorGrading/colorgrading.hlsl", a_root, "cs_5_0", "CSLUTGen", { { "TONEMAP_FUNC", "ACESTonemap" } }, "ColorCB", 1,
				sizeof(Color), color);
			!error.empty())
			return error;
		using Tonemap = TonemapConstants;
		const ABIField tonemap[]{ ABI_AS(Tonemap, exposure, "PPExposure"), ABI_AS(Tonemap, bloom, "PPBloom"), ABI_AS(Tonemap, game, "PPGame"),
			ABI_AS(Tonemap, creative, "PPCreative"), ABI_AS(Tonemap, night, "PPNight"), ABI_AS(Tonemap, nightTint, "PPNightTint"), ABI_AS(Tonemap, local0, "PPLocal0"),
			ABI_AS(Tonemap, local1, "PPLocal1"), ABI_AS(Tonemap, local2, "PPLocal2"), ABI_AS(Tonemap, local3, "PPLocal3"),
			ABI_AS(Tonemap, glare, "PPGlare"), ABI_AS(Tonemap, glareView, "PPGlareView"), ABI_AS(Tonemap, glareSource, "PPGlareSource"),
			ABI_AS(Tonemap, camera0, "PPCamera0"), ABI_AS(Tonemap, camera1, "PPCamera1"), ABI_AS(Tonemap, camera2, "PPCamera2"),
			ABI_AS(Tonemap, camera3, "PPCamera3"), ABI_AS(Tonemap, split, "PPSplit") };
		return CheckPassBuffer(std::filesystem::path(FO4CS_TEST_SHADER_DIR) / "TonemapProbe.hlsl", a_root, "ps_5_0", "main", {}, "PostProcessTonemap", 8, sizeof(Tonemap),
			tonemap);
	}

	std::string VerifyWetnessEffectsABI(const std::filesystem::path& a_root)
	{
		using namespace cs::features::wetness;
		const ABIField rain[]{
			ABI_AS(RainStreaksConstants, shell0Phase, "Shell0Phase"),
			ABI_AS(RainStreaksConstants, shell1Phase, "Shell1Phase"),
			ABI_AS(RainStreaksConstants, shell2Phase, "Shell2Phase"),
			ABI_AS(RainStreaksConstants, shellHeights, "ShellHeights"),
			ABI_AS(RainStreaksConstants, shellCounts, "ShellCounts"),
			ABI_AS(RainStreaksConstants, shellBiases, "ShellBiases"),
			ABI_AS(RainStreaksConstants, rainVel, "RainVel"),
			ABI_AS(RainStreaksConstants, camVel, "CamVel"),
			ABI_AS(RainStreaksConstants, streakParams, "StreakParams"),
			ABI_AS(RainStreaksConstants, opticalParams, "OpticalParams"),
			ABI_AS(RainStreaksConstants, viewport, "Viewport"),
			ABI_AS(RainStreaksConstants, camPosM, "CamPosM"),
			ABI_AS(RainStreaksConstants, occRow0, "OccRow0"),
			ABI_AS(RainStreaksConstants, occRow1, "OccRow1"),
			ABI_AS(RainStreaksConstants, occRow2, "OccRow2"),
			ABI_AS(RainStreaksConstants, blurAndAtmo, "BlurAndAtmo")
		};
		const auto path = a_root / "FO4/WetnessEffects/RainStreaks.hlsl";
		if (auto error = CheckPassBuffer(path, a_root, "cs_5_0", "CS_SceneBacklight",
				{ { "FO4CS_SUBSTRATE", "1" }, { "RAIN_BACKLIGHT_CS", "1" } }, "RainStreaksCB", 0, sizeof(RainStreaksConstants), rain);
			!error.empty())
			return error;
		if (auto error = CheckPassBuffer(path, a_root, "vs_5_0", "VS_RainStreak",
				{ { "FO4CS_SUBSTRATE", "1" }, { "RAIN_STREAK_VS", "1" } }, "RainStreaksCB", 0, sizeof(RainStreaksConstants), rain);
			!error.empty())
			return error;
		if (auto error = CheckPassBuffer(path, a_root, "ps_5_0", "PS_RainStreak",
				{ { "FO4CS_SUBSTRATE", "1" }, { "RAIN_STREAK_PS", "1" } }, "RainStreaksCB", 0, sizeof(RainStreaksConstants), rain);
			!error.empty())
			return error;

		const ABIField splash[]{
			ABI_AS(RainSplashesConstants, viewport, "Viewport"),
			ABI_AS(RainSplashesConstants, gridDims, "GridDims"),
			ABI_AS(RainSplashesConstants, camCellBase, "CamCellBase"),
			ABI_AS(RainSplashesConstants, camCellFrac, "CamCellFrac"),
			ABI_AS(RainSplashesConstants, camPosMod100, "CamPosMod100"),
			ABI_AS(RainSplashesConstants, rainVel, "RainVel"),
			ABI_AS(RainSplashesConstants, splashParams, "SplashParams"),
			ABI_AS(RainSplashesConstants, opticalParams, "OpticalParams"),
			ABI_AS(RainSplashesConstants, atmoFlags, "AtmoFlags"),
			ABI_AS(RainSplashesConstants, occRow0, "OccRow0"),
			ABI_AS(RainSplashesConstants, occRow1, "OccRow1"),
			ABI_AS(RainSplashesConstants, occRow2, "OccRow2"),
			ABI_AS(RainSplashesConstants, splashRanges, "SplashRanges"),
			ABI_AS(RainSplashesConstants, splashTuning, "SplashTuning")
		};
		const auto splashPath = a_root / "FO4/WetnessEffects/RainSplashes.hlsl";
		if (auto error = CheckPassBuffer(splashPath, a_root, "cs_5_0", "CS_BuildSplashes",
				{ { "FO4CS_SUBSTRATE", "1" }, { "RAIN_SPLASH_BUILD_CS", "1" } }, "RainSplashesCB", 0, sizeof(RainSplashesConstants), splash);
			!error.empty())
			return error;
		if (auto error = CheckPassBuffer(splashPath, a_root, "cs_5_0", "CS_FinalizeSplashArgs",
				{ { "FO4CS_SUBSTRATE", "1" }, { "RAIN_SPLASH_ARGS_CS", "1" } }, "RainSplashesCB", 0, sizeof(RainSplashesConstants), splash);
			!error.empty())
			return error;
		if (auto error = CheckPassBuffer(splashPath, a_root, "vs_5_0", "VS_RainSplash",
				{ { "FO4CS_SUBSTRATE", "1" }, { "RAIN_SPLASH_VS", "1" } }, "RainSplashesCB", 0, sizeof(RainSplashesConstants), splash);
			!error.empty())
			return error;
		if (auto error = CheckPassBuffer(splashPath, a_root, "ps_5_0", "PS_RainSplash",
				{ { "FO4CS_SUBSTRATE", "1" }, { "RAIN_SPLASH_PS", "1" } }, "RainSplashesCB", 0, sizeof(RainSplashesConstants), splash);
			!error.empty())
			return error;

		const ABIField curtain[]{
			ABI_AS(RainCurtainsConstants, farShellPhase, "FarShellPhase"),
			ABI_AS(RainCurtainsConstants, midShellPhase, "MidShellPhase"),
			ABI_AS(RainCurtainsConstants, shellDims, "ShellDims"),
			ABI_AS(RainCurtainsConstants, shellCounts, "ShellCounts"),
			ABI_AS(RainCurtainsConstants, shellBiases, "ShellBiases"),
			ABI_AS(RainCurtainsConstants, windAndSlant, "WindAndSlant"),
			ABI_AS(RainCurtainsConstants, noiseScroll, "NoiseScroll"),
			ABI_AS(RainCurtainsConstants, curtainParams, "CurtainParams"),
			ABI_AS(RainCurtainsConstants, viewport, "Viewport"),
			ABI_AS(RainCurtainsConstants, camPosM, "CamPosM"),
			ABI_AS(RainCurtainsConstants, occRow0, "OccRow0"),
			ABI_AS(RainCurtainsConstants, occRow1, "OccRow1"),
			ABI_AS(RainCurtainsConstants, occRow2, "OccRow2"),
			ABI_AS(RainCurtainsConstants, atmoFlags, "AtmoFlags")
		};
		const auto curtainPath = a_root / "FO4/WetnessEffects/RainCurtains.hlsl";
		if (auto error = CheckPassBuffer(curtainPath, a_root, "vs_5_0", "VS_RainCurtain",
				{ { "FO4CS_SUBSTRATE", "1" }, { "RAIN_CURTAIN_VS", "1" } }, "RainCurtainsCB", 0, sizeof(RainCurtainsConstants), curtain);
			!error.empty())
			return error;
		if (auto error = CheckPassBuffer(curtainPath, a_root, "ps_5_0", "PS_RainCurtain",
				{ { "FO4CS_SUBSTRATE", "1" }, { "RAIN_CURTAIN_PS", "1" } }, "RainCurtainsCB", 0, sizeof(RainCurtainsConstants), curtain);
			!error.empty())
			return error;

		const ABIField surfaceWet[]{
			ABI_AS(SurfaceWetnessConstants, viewport, "Viewport"),
			ABI_AS(SurfaceWetnessConstants, wetnessState, "WetnessState"),
			ABI_AS(SurfaceWetnessConstants, wetnessTuning, "WetnessTuning"),
			ABI_AS(SurfaceWetnessConstants, windAndFlags, "WindAndFlags"),
			ABI_AS(SurfaceWetnessConstants, camPosMod, "CamPosMod"),
			ABI_AS(SurfaceWetnessConstants, occCamDeltaUnits, "OccCamDeltaUnits"),
			ABI_AS(SurfaceWetnessConstants, occRow0, "OccRow0"),
			ABI_AS(SurfaceWetnessConstants, occRow1, "OccRow1"),
			ABI_AS(SurfaceWetnessConstants, occRow2, "OccRow2"),
			ABI_AS(SurfaceWetnessConstants, puddleParams, "PuddleParams"),
			ABI_AS(SurfaceWetnessConstants, puddleTiming, "PuddleTiming"),
			ABI_AS(SurfaceWetnessConstants, puddleWindScroll, "PuddleWindScroll")
		};
		const auto surfaceWetPath = a_root / "FO4/WetnessEffects/SurfaceWetness.hlsl";
		return CheckPassBuffer(surfaceWetPath, a_root, "ps_5_0", "PS_SurfaceWetness",
			{ { "FO4CS_SUBSTRATE", "1" }, { "SURFACE_WETNESS_PS", "1" } }, "SurfaceWetnessCB", 0, sizeof(SurfaceWetnessConstants), surfaceWet);
	}

	std::string VerifyScreenSpaceReflectionsABI(const std::filesystem::path& a_root)
	{
		using namespace cs::features::ssr;
		const ABIField fields[]{
			ABI(Constants, RenderDim),
			ABI(Constants, TraceDim),
			ABI(Constants, HiZInfo),
			ABI(Constants, PrevColorInfo),
			ABI(Constants, RayParams),
			ABI(Constants, FilterParams),
			ABI(Constants, Control),
			ABI(Constants, PrevView),
			ABI(Constants, PrevViewProj),
			ABI(Constants, CameraDelta),
			ABI(Constants, PassDims)
		};
		if (auto error = CheckPassBuffer(a_root / "FO4/ScreenSpaceReflections/TraceCS.hlsl", a_root, "cs_5_0", "main",
				{ { "FO4CS_SUBSTRATE", "1" } }, "SSRConstants", 0, sizeof(Constants), fields);
			!error.empty())
			return "TraceCS: " + error;
		if (auto error = CheckPassBuffer(a_root / "FO4/ScreenSpaceReflections/WaterTraceCS.hlsl", a_root, "cs_5_0", "CS_WaterTrace",
				{ { "FO4CS_SUBSTRATE", "1" } }, "SSRConstants", 0, sizeof(Constants), fields);
			!error.empty())
			return "WaterTraceCS: " + error;

		std::string error;
		const auto composite = Reflect(a_root, "DFComposite.hlsl",
			{ { "FO4CS_SUBSTRATE", "1" }, { "BSDFCOMPOSITE_PS_AMBIENT_IBL_CB47_FAMILY", "1" }, { "SCREEN_SPACE_REFLECTIONS", "1" } },
			"ps_5_0", error);
		if (!composite)
			return error;
		if (BindPoint(composite.Get(), "ScreenSpaceReflections::SSRDeferredTexture") != cs::render::kScreenSpaceReflectionsDeferredSlot)
			return "DFComposite: SSRDeferredTexture ABI slot mismatch";

		const auto water = Reflect(a_root, "Water.hlsl",
			{ { "FO4CS_SUBSTRATE", "1" }, { "BSWATER_PIXEL_SHADER", "1" }, { "PSHADER", "1" }, { "WATER", "1" },
				{ "REFLECTIONS", "1" }, { "SSLR", "1" }, { "SCREEN_SPACE_REFLECTIONS", "1" } },
			"ps_5_0", error);
		if (!water)
			return error;
		if (BindPoint(water.Get(), "ScreenSpaceReflections::SSRWaterTexture") != cs::render::kScreenSpaceReflectionsWaterSlot)
			return "Water: SSRWaterTexture ABI slot mismatch";
		return {};
	}
	std::string VerifyWaterEffectsABI(const std::filesystem::path& a_root)
	{
		using namespace cs::features::water_effects;
		const ABIField waveFields[]{
			ABI_AS(WaterWaveCBData, windAndTime, "WindAndTime"),
			ABI_AS(WaterWaveCBData, domainLengthsAndChop, "DomainLengthsAndChop"),
			ABI_AS(WaterWaveCBData, cascadeKMinAndDepth, "CascadeKMinAndDepth"),
			ABI_AS(WaterWaveCBData, cascadeKMaxAndNormalStrength, "CascadeKMaxAndNormalStrength"),
			ABI_AS(WaterWaveCBData, foamParams, "FoamParams")
		};
		if (auto error = CheckPassBuffer(a_root / "FO4/WaterEffects/WaterWaveCS.hlsl", a_root, "cs_5_0", "CS_InitSpectrum",
				{}, "WaterWaveCB", 0, sizeof(WaterWaveCBData), waveFields);
			!error.empty())
			return "WaterWaveCS: " + error;

		const ABIField hydroFields[]{
			ABI_AS(WaterHydroCBData, gridSize, "gGridSize"),
			ABI_AS(WaterHydroCBData, jfaStep, "gJfaStep"),
			ABI_AS(WaterHydroCBData, texelMeters, "gTexelMeters"),
			ABI_AS(WaterHydroCBData, pad0, "gPad0")
		};
		if (auto error = CheckPassBuffer(a_root / "FO4/WaterEffects/WaterHydroCS.hlsl", a_root, "cs_5_0", "main",
				{ { "CS_HYDRO_JFA", "1" } }, "HydroParams", 0, sizeof(WaterHydroCBData), hydroFields);
			!error.empty())
			return "WaterHydroCS: " + error;

		const ABIField rippleFields[]{
			ABI_AS(WaterRippleCBData, simParams, "SimParams"),
			ABI_AS(WaterRippleCBData, originAndShift, "OriginAndShift"),
			ABI_AS(WaterRippleCBData, hydroOriginAndFlow, "HydroOriginAndFlow"),
			ABI_AS(WaterRippleCBData, controlParams, "ControlParams"),
			ABI_AS(WaterRippleCBData, emitterPosRadius, "EmitterPosRadius"),
			ABI_AS(WaterRippleCBData, emitterVelMisc, "EmitterVelMisc")
		};
		if (auto error = CheckPassBuffer(a_root / "FO4/WaterEffects/WaterRipplesCS.hlsl", a_root, "cs_5_0", "CS_RippleStep",
				{}, "RippleParams", 0, sizeof(WaterRippleCBData), rippleFields);
			!error.empty())
			return "WaterRipplesCS: " + error;

		const ABIField splashFields[]{
			ABI_AS(WaterSplashCBData, viewport, "Viewport"),
			ABI_AS(WaterSplashCBData, camOriginM, "CamOriginM"),
			ABI_AS(WaterSplashCBData, gridAnchor, "GridAnchor"),
			ABI_AS(WaterSplashCBData, hydroOriginAndExtent, "HydroOriginAndExtent"),
			ABI_AS(WaterSplashCBData, simAndWeather, "SimAndWeather"),
			ABI_AS(WaterSplashCBData, flagsAndCounts, "FlagsAndCounts"),
			ABI_AS(WaterSplashCBData, assetAndEventMeta, "AssetAndEventMeta"),
			ABI_AS(WaterSplashCBData, playerPosAndMask, "PlayerPosAndMask"),
			ABI_AS(WaterSplashCBData, simStepParams, "SimStepParams"),
			ABI_AS(WaterSplashCBData, cellWaterZ, "CellWaterZ"),
			ABI_AS(WaterSplashCBData, actorEventPosBirth, "ActorEventPosBirth"),
			ABI_AS(WaterSplashCBData, actorEventVelPower, "ActorEventVelPower")
		};
		if (auto error = CheckPassBuffer(a_root / "FO4/WaterEffects/WaterSplashes.hlsl", a_root, "cs_5_0", "CS_EmitSurfaceSplashes",
				{ { "FO4CS_SUBSTRATE", "1" }, { "WATER_SPLASH_SURFACE_CS", "1" } }, "WaterSplashCB", 0, sizeof(WaterSplashCBData), splashFields);
			!error.empty())
			return "WaterSplashes: " + error;

		std::string error;
		const auto waterPs = Reflect(a_root, "Water.hlsl",
			{ { "FO4CS_SUBSTRATE", "1" }, { "BSWATER_PIXEL_SHADER", "1" }, { "PSHADER", "1" },
				{ "WATER", "1" }, { "WATER_EFFECTS", "1" }, { "DEPTH", "1" } },
			"ps_5_0", error);
		if (!waterPs)
			return error;
		if (BindPoint(waterPs.Get(), "WaterWaveDisplacement") != cs::render::kWaterWaveSlot.first ||
			BindPoint(waterPs.Get(), "WaterWaveDerivatives") != cs::render::kWaterWaveSlot.first + 1u ||
			BindPoint(waterPs.Get(), "WaterDetailNormals") != cs::render::kWaterSurfaceAssetsSlot.first ||
			BindPoint(waterPs.Get(), "WaterVoronoiLut") != cs::render::kWaterSurfaceAssetsSlot.first + 1u ||
			BindPoint(waterPs.Get(), "WaterSeaCurrentNoise") != cs::render::kWaterSurfaceAssetsSlot.first + 2u ||
			BindPoint(waterPs.Get(), "WaterWindNoise") != cs::render::kWaterSurfaceAssetsSlot.first + 3u ||
			BindPoint(waterPs.Get(), "WaterFoamState") != cs::render::kWaterFoamSlot.first ||
			BindPoint(waterPs.Get(), "WaterFoamTile") != cs::render::kWaterFoamSlot.first + 1u ||
			BindPoint(waterPs.Get(), "WaterCnoidalLut") != cs::render::kWaterFoamSlot.first + 2u ||
			BindPoint(waterPs.Get(), "WaterHydroMap") != cs::render::kWaterHydroSlot.first ||
			BindPoint(waterPs.Get(), "WaterFlowMap") != cs::render::kWaterHydroSlot.first + 1u ||
			BindPoint(waterPs.Get(), "WaterHydroInput") != cs::render::kWaterHydroSlot.first + 2u ||
			BindPoint(waterPs.Get(), "WaterInteractionMap") != cs::render::kWaterRipplesSlot.first ||
			BindPoint(waterPs.Get(), "WaterRiverDetailWave") != cs::render::kWaterRiverAssetsSlot.first ||
			BindPoint(waterPs.Get(), "WaterRiverFoamNSH") != cs::render::kWaterRiverAssetsSlot.first + 1u) {
			return "Water PS: water texture slot ABI mismatch";
		}

		const auto waterHs = Reflect(a_root, "Water.hlsl",
			{ { "FO4CS_SUBSTRATE", "1" }, { "HSHADER", "1" }, { "BSWATER_HULL_SHADER", "1" },
				{ "WATER", "1" }, { "WATER_EFFECTS", "1" }, { "BSWATER_SUBPATCH_INSTANCING", "1" }, { "SUBPATCH_ID_OFFSET", "0" } },
			"hs_5_0", error, nullptr, "HS_Main");
		if (!waterHs)
			return error;
		if (BindPoint(waterHs.Get(), "WaterHydroMap") != cs::render::kWaterHydroSlot.first)
			return "Water HS: WaterHydroMap slot ABI mismatch";

		const auto waterDs = Reflect(a_root, "Water.hlsl",
			{ { "FO4CS_SUBSTRATE", "1" }, { "DSHADER", "1" }, { "BSWATER_DOMAIN_SHADER", "1" },
				{ "WATER", "1" }, { "WATER_EFFECTS", "1" } },
			"ds_5_0", error, nullptr, "DS_Main");
		if (!waterDs)
			return error;
		if (BindPoint(waterDs.Get(), "WaterWaveDisplacement") != cs::render::kWaterWaveSlot.first ||
			BindPoint(waterDs.Get(), "WaterVoronoiLut") != cs::render::kWaterSurfaceAssetsSlot.first + 1u ||
			BindPoint(waterDs.Get(), "WaterWindNoise") != cs::render::kWaterSurfaceAssetsSlot.first + 3u ||
			BindPoint(waterDs.Get(), "WaterCnoidalLut") != cs::render::kWaterFoamSlot.first + 2u ||
			BindPoint(waterDs.Get(), "WaterHydroMap") != cs::render::kWaterHydroSlot.first ||
			BindPoint(waterDs.Get(), "WaterHydroInput") != cs::render::kWaterHydroSlot.first + 2u) {
			return "Water DS: water texture slot ABI mismatch";
		}

		const auto causticsDebug = Reflect(a_root, "FO4/WaterEffects/Debug.hlsl",
			{ { "FO4CS_SUBSTRATE", "1" }, { "PSHADER", "1" } }, "ps_5_0", error);
		if (!causticsDebug)
			return error;
		if (BindPoint(causticsDebug.Get(), "WaterCaustics") != cs::render::kWaterCausticsSlot.first ||
			BindPoint(causticsDebug.Get(), "SampColorSampler") != cs::render::kWaterCausticsSamplerSlot.first) {
			return "WaterEffects/Debug: caustics slot ABI mismatch";
		}
		return {};
	}
#undef ABI
#undef ABI_AS
}

std::string VerifyShaderABI(const std::filesystem::path& a_root)
{
	if (auto error = VerifySubstrateABI(a_root); !error.empty())
		return "substrate ABI: " + error;
	if (auto error = VerifySSGIABI(a_root); !error.empty())
		return "SSGI ABI: " + error;
	if (auto error = VerifyScreenSpaceReflectionsABI(a_root); !error.empty())
		return "Screen Space Reflections ABI: " + error;
	if (auto error = VerifySubsurfaceScatteringABI(a_root); !error.empty())
		return "Subsurface Scattering ABI: " + error;
	if (auto error = VerifyLightLimitFixABI(a_root); !error.empty())
		return "Light Limit Fix ABI: " + error;
	if (auto error = VerifySkylightingABI(a_root); !error.empty())
		return "Skylighting ABI: " + error;
	if (auto error = VerifyIBLABI(a_root); !error.empty())
		return "IBL ABI: " + error;
	if (auto error = VerifySunCascadeMirrorABI(a_root); !error.empty())
		return "Sun Cascade Mirror ABI: " + error;
	if (auto error = VerifyCloudShadowsABI(a_root); !error.empty())
		return "Cloud Shadows ABI: " + error;
	if (auto error = VerifyVanillaPBRABI(a_root); !error.empty())
		return "Vanilla PBR ABI: " + error;
	if (auto error = VerifyTranslucencyABI(a_root); !error.empty())
		return "Translucency ABI: " + error;
	if (auto error = VerifyAtmosphereABI(a_root); !error.empty())
		return "Sky & Atmosphere ABI: " + error;
	if (auto error = VerifyPostProcessingABI(a_root); !error.empty())
		return "Post Processing ABI: " + error;
	if (auto error = VerifyWetnessEffectsABI(a_root); !error.empty())
		return "Rain & Wetness ABI: " + error;
	if (auto error = VerifyWaterEffectsABI(a_root); !error.empty())
		return "Water Effects ABI: " + error;
	return {};
}
