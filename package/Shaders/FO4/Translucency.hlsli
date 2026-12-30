#ifndef FO4_TRANSLUCENCY_HLSLI
#define FO4_TRANSLUCENCY_HLSLI

// The translucent surfaces of the unified PBR pipeline: a clear body with a substrate on it (paint, dirt, print, metal
// leaf, threads). The substrate is the opaque pipeline's FO4PBR::Surface and comes through the same three entries:
//   L0  vanilla textures, read as a film on clean glass;
//   L1  *_orm.dds / *_pbr.dds in the mask slot: roughness, metallic, AO and, in alpha, the body's thickness;
//   L2  a sidecar JSON over either, with the opaque materials' keys.
// The functions of the opaque pipeline light it. Then one transmission model decides what passes (UE 5.7's thin
// translucent, HDRP's refraction sphere, Community Shaders' fabric), and the pixel leaves through dual-source blending:
// framebuffer = Color + framebuffer * Transmittance, per channel.
#include "ExtendedTranslucency/ExtendedTranslucency.hlsli"
#include "FO4/AmbientConsumer.hlsli"
#include "FO4/FO4ShaderData.hlsli"
#include "FO4/ForwardPosition.hlsli"
#include "FO4/LinearSampler.hlsli"
#include "FO4/PBR.hlsli"
#include "FO4/Permutation.hlsli"

#define EFFECT
#include "FO4/ShadowSamplingConsumer.hlsli"
#if defined(PHYSICAL_SHADOWS)
#	include "FO4/SunCascadeShadow.hlsli"
#endif
#if defined(LIGHT_LIMIT_FIX)
#	include "FO4/LightLimitFixForward.hlsli"
#endif
#if defined(GLOBAL_ILLUMINATION)
#	include "FO4/GlobalIlluminationConsumer.hlsli"
#	include "FO4/VoxelLocalShadow.hlsli"
#endif
// t30 and t31, the forward draws' live cube.
#include "FO4/DynamicCubemaps/DynamicCubemaps.hlsli"
#include "FO4/LiveReflections.hlsli"
#define SSR_CONSTANTS_REGISTER b13
#include "FO4/ScreenSpaceReflections/RayCast.hlsli"

namespace FO4Translucency
{
	static const uint kModelStock = 0;
	static const uint kModelThin = 1;    // a sheet: panes, bottles, visors (stock alpha blend)
	static const uint kModelCoat = 2;    // one clear interface over whatever lies behind: additive shells
	static const uint kModelOpaque = 3;  // one clear interface over an opaque substrate: draws without blending
	static const uint kModelSolid = 4;   // a full body: lenses, crystals
	static const uint kModelFabric = 5;  // threads with gaps

	// L0: the mask is the object's own specular map, R = specular level, G = smoothness.
	static const uint kFlagGlossMap = 1u << 0;
	// L0: the falloff grows towards grazing angles, an authored stand-in for Fresnel.
	static const uint kFlagFresnelFalloff = 1u << 1;
	// L1: the mask is an ORM texture.
	static const uint kFlagPbrTexture = 1u << 2;
	// L2: a sidecar speaks for the material, and states the body's color.
	static const uint kFlagSidecar = 1u << 3;
	static const uint kFlagTransmittanceColor = 1u << 4;
	// What the stock effect variant computes.
	static const uint kFlagBaseTexture = 1u << 5;
	static const uint kFlagColorFalloff = 1u << 6;
	static const uint kFlagAlphaFalloff = 1u << 7;
	static const uint kFlagSoftEdges = 1u << 8;
	static const uint kFlagPaletteColor = 1u << 9;
	static const uint kFlagPaletteAlpha = 1u << 10;
	static const uint kFlagLit = 1u << 11;
	static const uint kFlagDebugModel = 1u << 12;
	static const uint kFlagDebugSource = 1u << 13;
	// The background is seen bent or blurred.
	static const uint kFlagSeeThrough = 1u << 14;
	// Back/inner wall pass of a two-pass hollow vessel or solid body.
	static const uint kFlagBackPass = 1u << 15;
	// Second pass of kModelSolid: internal back-wall reflection and total internal reflection (TIR).
	static const uint kFlagSolidBackPass = 1u << 16;

	// Mirrors cs::features::translucency::DrawCB (ABI-checked in ShaderABIChecks.cpp).
	cbuffer TranslucencyDraw : register(b11)
	{
		uint Model;
		uint Flags;
		float ReflectionWeight;  // L0: 0 where the material turns its environment map off
		float FacingOpacity;     // the falloff's value at normal incidence (kFlagFresnelFalloff)

		float3 TransmittanceColor;  // of the body at normal incidence
		float IndexOfRefraction;

		float Thickness;   // of a solid body, in units
		float Dispersion;  // KHR_materials_dispersion: 20 / Abbe number
		float MaterialAlpha;
		float BackgroundLevels;  // mips of the background copy; 0 without one

		float Roughness;      // clear glass interface roughness where no texture gives it
		float FilmOpacity;    // L2 multiplier on surface dirt/paint film opacity
		float FilmRoughness;  // L2 explicit substrate film roughness [0.04..1]; < 0 uses auto
		float DrawPad;

		FO4PBR::PbrMaterialOverride Sidecar;
	};

	// The picture before the frame's first glass, render-sized, with a mip chain.
	Texture2D<float4> TranslucencyBackground : register(t56);

	// The opaque scene's depth pyramid, from Screen Space Reflections.
	Texture2D<float> ReflectionDepth : register(t57);

	struct Material
	{
		FO4PBR::Surface substrate;
		float glassRoughness;  // clear glass interface / transmission roughness (decoupled from surface dirt film)
		float opacity;         // share of the body the substrate hides at normal incidence
		float3 transmittance;  // of the body at normal incidence
		float thickness;       // of the body, over Thickness
		float clean;           // share of the clear interface that is there
		float coverage;        // a texture's holes and a fading object hold no surface
		float lit;             // the rest of the substrate shines by itself
		float3 unlit;
	};

	struct Geometry
	{
		float3 positionVS;
		float3 positionWS;  // camera-relative
		float3 V;
		float3 N;  // faces the camera
		float3 T;
		float3 B;
		float NdotV;
		float normalVariance;
		bool firstPerson;
	};

	// What the G-buffer would hold for an opaque surface; the lighting functions read it.
	struct Texels
	{
		float4 albedo;
		float4 material;
		float4 environment;
	};

	struct Optics
	{
		float opacity;         // of the substrate along the view ray
		float2 sides;          // of the light on the substrate: share from the camera's side, share from behind
		float3 reflectance;    // of the interface
		float3 specular;       // the surface's whole reflection over the interface's
		float3 transmittance;  // of what lies behind
	};

	struct Lighting
	{
		float3 diffuse;   // per unit of albedo
		float3 ambient;   // with the albedo
		float3 scatter;   // the subsurface lobe
		float3 specular;  // of a whole interface
	};

	float Max3(float3 v)
	{
		return max(v.x, max(v.y, v.z));
	}

	float Min3(float3 v)
	{
		return min(v.x, min(v.y, v.z));
	}

	bool HasFlag(uint flag)
	{
		return (Flags & flag) != 0u;
	}

	// Mean color of an authored cube.
	float3 GetCubeMean(TextureCube<float4> cube, SamplerState cubeSampler)
	{
		uint width, height, levels;
		cube.GetDimensions(0, width, height, levels);
		const float mip = float(levels - 1);
		return (cube.SampleLevel(cubeSampler, float3(1.0, 0.0, 0.0), mip).xyz + cube.SampleLevel(cubeSampler, float3(-1.0, 0.0, 0.0), mip).xyz +
				   cube.SampleLevel(cubeSampler, float3(0.0, 1.0, 0.0), mip).xyz + cube.SampleLevel(cubeSampler, float3(0.0, -1.0, 0.0), mip).xyz +
				   cube.SampleLevel(cubeSampler, float3(0.0, 0.0, 1.0), mip).xyz + cube.SampleLevel(cubeSampler, float3(0.0, 0.0, -1.0), mip).xyz) /
		       6.0;
	}

	// A colored film on glass is colored glass, as deep as the film covers it.
	float3 GetFilmTint(float3 film, float opacity)
	{
		return lerp(1.0, film / max(Max3(film), 1e-3), opacity);
	}

	// L0, and L2 over vanilla textures. Stock multiplies the painted reflection by the film's alpha, so an artist had to hide
	// the background to make clean glass shine. The film keeps the share of the alpha that its own brightness earned, and all
	// of the light the artist gave it.
	//   film     the color the effect shader blends, and its alpha without the fades
	//   painted  mean color of the authored reflection at this texel
	//   cube     mean color of the authored cube
	//   mask     the mask texel; maskMean its texture's mean
	Material GetVanillaMaterial(float3 film, float alpha, float3 painted, float3 cube, float2 mask, float maskMean, float normalAlpha)
	{
		Material m;
		const bool glass = Model == kModelThin || Model == kModelSolid;
		// A clear body reflects by its index of refraction; a level of 0.2 is F0 = 0.04. Its specular map belongs to the opaque
		// parts on the same sheet: the effect shader never reads the smoothness, so clean glass uses Roughness while opaque dirt/paint
		// films (m.opacity > 0) blend to realistic matte-to-satin film roughness instead of mirror-shiny 0.05 dirt.
		const bool glossMap = HasFlag(kFlagGlossMap) && !glass;
		const float filmLuminance = Color::RGBToLuminance(film);
		const float share = filmLuminance / max(filmLuminance + Color::RGBToLuminance(painted), 1e-4);
		const float baseOpacity = glass && alpha < 0.999 ? 1.0 - pow(1.0 - alpha, share) : alpha;
		m.opacity = saturate(baseOpacity * FilmOpacity);
		const float3 pigment = film * (alpha / max(baseOpacity, 1e-3));
		m.substrate = FO4PBR::ApplyOverride(Sidecar, false, saturate(pigment), 0.0, glossMap ? mask.y : 1.0 - Roughness, glossMap ? mask.x : 0.2, false, 0.0);
		m.glassRoughness = m.substrate.roughness;
		if (glass) {
			// Estimate: dry dust/grime/aged paint on glass has roughness ~0.72 (or authored gloss map clamped to [0.25, 0.92]);
			// clean areas (m.opacity == 0) remain crisp glass at m.glassRoughness.
			const float autoFilmRough = HasFlag(kFlagGlossMap) ? clamp(1.0 - mask.y, 0.25, 0.92) : 0.72;
			const bool hasExplicitFilmRough = FilmRoughness >= 0.0;
			const bool l2OverridesRough = (Sidecar.Flags & FO4PBR::kOverrideFlagOverrideRoughness) != 0u;
			if (hasExplicitFilmRough || !l2OverridesRough) {
				const float filmRough = hasExplicitFilmRough ? clamp(FilmRoughness, 0.04, 1.0) : autoFilmRough;
				m.substrate.roughness = lerp(m.glassRoughness, filmRough, m.opacity);
			}
		}
		// A cube in the color of a substance (copper, bronze) paints the body where no film does. Estimate from the cubes of the
		// game's glass: rooms and skies stay below a saturation of 0.4, except the Memory Den's; substances begin at 0.53.
		const float cubeMax = max(Max3(cube), 1e-3);
		const float3 body = lerp(1.0, cube / cubeMax, smoothstep(0.4, 0.7, 1.0 - Min3(cube) / cubeMax) * (1.0 - share));
		// An additive film only adds.
		m.transmittance = (HasFlag(kFlagTransmittanceColor) ? TransmittanceColor : body) * (glass ? GetFilmTint(film, m.opacity) : 1.0);
		m.thickness = 1.0;
		// The mask only says where the reflection is weaker than elsewhere.
		m.clean = ReflectionWeight * normalAlpha * (glossMap ? 1.0 : saturate(mask.x / max(maskMean, 1e-3)));
		m.coverage = 1.0;
		m.lit = 1.0;
		m.unlit = pigment;
		return m;
	}

	// L1, and L2 over it: the opaque pipeline's texture set. The color texture is the film, its alpha the film's cover;
	// bodyColor, the material's own color, is the glass.
	Material GetPbrMaterial(float3 baseColor, float opacity, float3 bodyColor, float4 orm)
	{
		Material m;
		m.substrate = FO4PBR::ApplyOverride(Sidecar, true, baseColor, orm.xyz, 0.0, 0.0, false, 0.0);
		m.glassRoughness = m.substrate.roughness;
		m.opacity = saturate(opacity * FilmOpacity);
		if (FilmRoughness >= 0.0)
			m.substrate.roughness = lerp(m.glassRoughness, clamp(FilmRoughness, 0.04, 1.0), m.opacity);
		m.transmittance = pow(max(HasFlag(kFlagTransmittanceColor) ? TransmittanceColor : bodyColor, 1e-3), orm.w) * GetFilmTint(baseColor, m.opacity);
		m.thickness = orm.w;
		m.clean = 1.0;
		m.coverage = smoothstep(0.0, 0.1, orm.w);
		m.lit = 1.0;
		m.unlit = 0.0;
		return m;
	}

	// Tokuyoshi and Kaplanyan 2019, "Improved Geometric Specular Antialiasing": the normal's screen-space variance
	// (sigma^2 = 0.15915494) widens the lobe, up to kappa = 0.18.
	float GetNormalVariance(float3 normal)
	{
		const float3 dx = ddx(normal);
		const float3 dy = ddy(normal);
		return min(2.0 * 0.15915494 * (dot(dx, dx) + dot(dy, dy)), 0.18);
	}

	// tangent, bitangent, vertexNormal, eyeVector: the vertex shader's; normalMap: the texel's x and y.
	Geometry GetGeometry(float4 position, float3 tangent, float3 bitangent, float3 vertexNormal, float2 normalMap, float3 eyeVector)
	{
		Geometry g;
		// The engine's vertex shader turns the normal twice by the object's rotation where the variant has a view falloff, the
		// tangents once in every variant. Their cross product is the authored normal on 99.8 percent of the game's glass.
		const float3 crossed = cross(tangent, bitangent);
		const float3 normal = dot(crossed, crossed) > 0.01 ? normalize(crossed) : vertexNormal;
		const float3 bump = tangent * normalMap.x + bitangent * normalMap.y;
		const float normalZ = sqrt(1.0 - min(dot(normalMap, normalMap), 1.0));
		g.normalVariance = GetNormalVariance(normalize(bump + normal * normalZ));
		g.firstPerson = FO4Depth::IsFirstPerson(position.z);
		[branch] if (g.firstPerson)
		{
			// FO4 BSEffectShader::SetupGeometry transforms world-space kEyePosition by the camera-local first-person
			// inverse world matrix, so eyeVector points along the player's world coordinates instead of toward the
			// first-person camera. Reconstruct the view ray directly from the screen pixel and clamp clip w to the
			// first-person arm-length envelope so Fresnel and atmospheric fog stay exact on optics and visors.
			const float3 ray = FO4Forward::ViewDirection(position.xyz);
			g.V = normalize(FrameBuffer::ViewToWorld(-ray, false));
			const float fpDepth = clamp(position.w, 1.0, 140.0);
			g.positionVS = ray * (fpDepth / max(ray.z, 0.1));
			g.positionWS = FrameBuffer::ViewToWorld(g.positionVS);
		}
		else
		{
			g.positionVS = FO4Forward::ViewPosition(position.xyz);
			g.positionWS = FrameBuffer::ViewToWorld(g.positionVS);
			g.V = -normalize(g.positionWS);
		}
		// The frames are left- and right-handed, and panes are seen from behind.
		g.N = normalize(bump + normal * (dot(normal, g.V) < 0.0 ? -normalZ : normalZ));
		// Keep a bent normal's reflection above the surface.
		g.N = normalize(g.N + g.V * max(0.02 - dot(g.N, g.V), 0.0));
		g.NdotV = saturate(dot(g.N, g.V));
		g.T = normalize(tangent);
		g.B = normalize(bitangent);
		return g;
	}

	Texels GetTexels(Material m, float opacity, float normalVariance)
	{
		Texels t;
		const FO4PBR::Surface s = m.substrate;
		const float a = s.roughness * s.roughness;
		const float coatA = s.auxRoughness * s.auxRoughness;
		// A coat lies on the whole surface; metal, fuzz and subsurface belong to the substrate.
		const bool coat = FO4PBR::IsClearCoat(s.materialClass);
		t.albedo = float4(s.baseColor, coat ? s.layerWeight : s.layerWeight * opacity);
		t.material = float4(sqrt(sqrt(saturate(a * a + normalVariance))), s.metallic * opacity, s.materialAO, s.materialClass);
		t.environment = float4(FO4PBR::EncodeDielectricF0(s.dielectricF0), coat ? sqrt(sqrt(saturate(coatA * coatA + normalVariance))) : s.auxRoughness, s.auxTint, 0.0);
		return t;
	}

	// The reflected share of light from everywhere, the split-sum of FO4PBR::EvaluateIndirectSpecular.
	float3 GetReflectance(Texels t, float NdotV)
	{
		const float3 F0 = lerp(FO4PBR::DecodeDielectricF0(t.environment.x).xxx, t.albedo.rgb, t.material.y);
		const float3 base = FO4PBR::EvaluateEnvBRDF(t.material.x, NdotV, F0);
		if (!FO4PBR::IsClearCoat(t.material.w))
			return base;
		const float coat = t.albedo.w * FO4PBR::EvaluateEnvBRDF(t.environment.y, NdotV, 0.04.xxx).x;
		return coat + (1.0 - coat) * base;
	}

	Optics GetOptics(Material m, Geometry g, out Texels t)
	{
		Optics o;
		// Cosine of the ray inside the body.
		const float cosT = sqrt(1.0 - (1.0 - g.NdotV * g.NdotV) / (IndexOfRefraction * IndexOfRefraction));
		o.opacity = m.opacity;
		if (Model == kModelThin || Model == kModelSolid)
			o.opacity = 1.0 - pow(saturate(1.0 - m.opacity), 1.0 / cosT);
		else if (Model == kModelFabric)
			o.opacity = saturate(ExtendedTranslucency::GetViewDependentAlphaFabric2D(saturate(m.opacity), g.V, float3x3(g.T, g.B, g.N)));
		else if (Model == kModelOpaque)
			o.opacity = 1.0;
		t = GetTexels(m, o.opacity, g.normalVariance);

		const float interfaceShare = Model == kModelFabric ? o.opacity : m.clean;
		const float3 R = GetReflectance(t, g.NdotV) * interfaceShare;
		o.reflectance = R;
		o.specular = interfaceShare;
		// What the substrate hides; an additive film hides nothing.
		const float cover = Model == kModelCoat ? 0.0 : o.opacity;
		// Light from the camera's side as on an opaque surface. Estimate: a sparse film passes on as much of the light from
		// behind, a dense one none; both together stay below the light that falls in.
		o.sides = float2(1.0, 1.0 - cover);
		const float3 body = pow(max(m.transmittance, 1e-3), Model == kModelSolid ? cosT : 1.0 / cosT) * (1.0 - cover);
		if (Model == kModelThin) {
			// UE 5.7 PathTracingFresnel.ush, ComputeThinSlabWeights: two interfaces and every bounce between them.
			const float3 once = (1.0 - R) * body;
			const float3 bounces = 1.0 / max(1.0 - R * R * body * body, 1e-3);
			o.transmittance = once * (1.0 - R) * bounces;
			o.specular *= 1.0 + once * once * bounces;
		} else if (Model == kModelSolid)
			// The chord of the refraction sphere is its diameter times cosT.
			o.transmittance = (1.0 - R) * (1.0 - R) * body;
		else if (Model == kModelCoat)
			o.transmittance = (1.0 - R) * body;
		else
			o.transmittance = 1.0 - cover;
		return o;
	}

	// UE 5.7 BRDF.ush New_a2: a sphere light of the given angular radius widens the lobe by its own size.
	float WidenRoughness(float roughness, float sinAlpha, float VdotH)
	{
		const float a = roughness * roughness;
		const float a2 = a * a + 0.25 * sinAlpha * (3.0 * a + sinAlpha) / (VdotH + 0.001);
		return sqrt(sqrt(saturate(a2)));
	}

	// Each lighting function appears once below, in a loop where it is needed more often: every copy would be inlined.
	Lighting GetLight(Geometry g, Texels t, float2 sides, float3 L, float3 color, float sinAlpha, bool highlight)
	{
		Lighting l = (Lighting)0;
		[branch] if (sides.x > 0.0)
		{
			// Light from behind falls on the other face, seen from the mirrored side.
			const bool behind = dot(g.N, L) < 0.0;
			l.diffuse = color * ((behind ? sides.y : sides.x) *
									FO4PBR::EvaluateDirectDiffuseEx(behind ? -g.N : g.N, behind ? g.V - 2.0 * g.NdotV * g.N : g.V, L, t.material, t.albedo, t.environment));
			[branch] if (FO4PBR::IsSubsurface(t.material.w))
				l.scatter = FO4PBR::EvaluateSubsurfaceTransmission(color, g.N, g.V, L, t.material, t.albedo, t.environment);
		}
		[branch] if (highlight)
		{
			const float VdotH = sqrt(saturate(0.5 + 0.5 * dot(g.V, L)));
			t.material.x = WidenRoughness(t.material.x, sinAlpha, VdotH);
			if (FO4PBR::IsClearCoat(t.material.w))
				t.environment.y = WidenRoughness(t.environment.y, sinAlpha, VdotH);
			l.specular = color * FO4PBR::EvaluateDirectSpecularEx(g.N, g.V, L, t.material, t.albedo, t.environment);
		}
		return l;
	}

	float GetSunShadow(Geometry g, float2 pixel)
	{
#if defined(PHYSICAL_SHADOWS)
		[branch] if ((FO4SharedData::EnabledPhysicalShadows & 1u) != 0u) return FO4SunCascadeShadow::GetWaterSurfaceShadow(g.positionWS, pixel);
#endif
		return ShadowSampling::GetWorldShadow(g.positionWS, FrameBuffer::CameraPosAdjust.xyz);
	}

	void AddLighting(Lighting one, float3 light, inout Lighting l)
	{
		l.diffuse += one.diffuse * light;
		l.scatter += one.scatter * light;
		l.specular += one.specular * light;
	}

	void AddSun(Geometry g, Texels t, float2 sides, float2 pixel, inout Lighting l)
	{
		// The sun's disc is 0.267 degrees in radius.
		const Lighting sun = GetLight(g, t, sides, SharedData::DirLightDirection.xyz, ShadowSampling::GetDirectionalLighting(), 0.00466, true);
		[branch] if (Max3(sun.diffuse + sun.scatter + sun.specular) > 1e-4)
			AddLighting(sun, GetSunShadow(g, pixel), l);
	}

#if defined(LIGHT_LIMIT_FIX)
	void AddLamps(Geometry g, Optics o, Texels t, float2 sides, float2 pixel, inout Lighting l)
	{
		// An E27/A19 bulb is 60 mm across; 1 unit is 1.428 cm.
		static const float kBulbRadius = 2.1;
		uint lightOffset, lightCount;
		FO4LightLimitFix::GetClusterLights(g.positionVS, lightOffset, lightCount);
		const float specScale = Max3(o.specular);
		[loop] for (uint i = 0; i < lightCount; ++i)
		{
			const uint lightIndex = LightLimitFix::lightList[lightOffset + i];
			const LightLimitFix::Light light = LightLimitFix::lights[lightIndex];
			if (FO4LightLimitFix::IsClusterLightSkipped(light))
				continue;
			const float3 toLight = light.positionWS.xyz - g.positionWS;
			const float distance = max(length(toLight), kBulbRadius);
			// The clusters list lamps by their boxes.
			if (distance * light.invRadius >= 1.0)
				continue;
			// The surface before the shadows: clear glass mirrors few of the lamps around it.
			// Bit 6: a fill light without highlights, as on water.
			const Lighting lamp = GetLight(g, t, sides, toLight / distance, 1.0, kBulbRadius / distance, (light.lightFlags & (1u << 6)) == 0u);
			const float3 weightedUnlit = (lamp.diffuse + lamp.scatter) * o.opacity + lamp.specular * specScale;
			[branch] if (Max3(abs(weightedUnlit)) <= 1e-4) continue;
			float3 color = FO4LightLimitFix::GetEffectLightColor(lightIndex, light, g.positionVS, g.positionWS, pixel);
			// The local BRDF of inverse-square lights carries the 1/pi of FO4LightLimitFix::GetColor.
			if ((light.lightFlags & LightLimitFix::LightFlags::InverseSquare) != 0)
				color *= Color::BRDFScale;
			[branch] if (Max3(color) <= 1e-4) continue;
#	if defined(GLOBAL_ILLUMINATION)
			// Only spend a 3D voxel shadow raymarch when this lamp's actual weighted contribution to this glass pixel is visible.
			const float3 visibleEnergy = weightedUnlit * color;
			[branch] if (Max3(visibleEnergy) > 0.015 &&
						 (light.lightFlags & (FO4LightLimitFix::kLightFlagFakeFill | FO4LightLimitFix::kLightFlagNoVoxelShadow | LightLimitFix::LightFlags::ShadowCaster)) == 0u &&
						 FO4VoxelLocalShadow::IsActive())
			{
				color *= FO4VoxelLocalShadow::Evaluate(g.positionWS + FrameBuffer::CameraPosAdjust.xyz, dot(g.N, toLight) < 0.0 ? -g.N : g.N,
					light.positionWS.xyz + FrameBuffer::CameraPosAdjust.xyz);
			}
#	endif
			AddLighting(lamp, color, l);
		}
	}
#endif

	// Ambient and bounce on both faces.
	float3 GetAmbient(Geometry g, float2 sides, float3 albedo, float opacity)
	{
		float3 result = 0.0;
		const uint faces = sides.y > 0.02 ? 2 : 1;
		[loop] for (uint i = 0; i < faces; ++i)
		{
			const float3 normal = i == 0 ? g.N : -g.N;
			float3 light = FO4Ambient::DiffuseAlbedo(g.positionVS, normal, albedo, 1.0);
#if defined(GLOBAL_ILLUMINATION)
			[branch] if (FO4GI::IsBounceActive() && (i == 0 || opacity * sides.y > 0.05))
				light += FO4GI::SampleForwardBounce(g.positionWS + FrameBuffer::CameraPosAdjust.xyz, normal, -g.V) * albedo;
#endif
			result += light * (i == 0 ? sides.x : sides.y);
		}
		return result;
	}

	// What the reflected ray meets on the screen, traced by the pixel itself as in UE's translucent base pass
	// (ForwardLightingCommon.ush, MATERIAL_SSR). UE reads last frame's color, which holds the glass and its own reflections;
	// the picture before the glass does not repeat them. Premultiplied by its confidence.
	float4 GetScreenReflection(Geometry g, float3 normalVS, float roughness, float reflectanceMax)
	{
		// Skip first-person (different projection), inner/back walls (concave vessels use live cube, saving 50% SSR cost
		// and avoiding interior self-hits), negligible reflection weight, and distant glass (>48 m, smoothly faded 28..48 m).
		const float distUnits = length(g.positionVS);
		const float distFade = 1.0 - smoothstep(28.0 * 70.0, 48.0 * 70.0, distUnits);
		[branch] if (RenderDim.x == 0.0 || BackgroundLevels == 0.0 || g.firstPerson || HasFlag(kFlagBackPass) ||
					 roughness >= RayParams.y || reflectanceMax < 0.03 || distFade <= 1e-3) return 0.0;
		// Start hierarchical Hi-Z march at mip 1 (2x2) with a 16-step budget while refining to exact mip 0 on hit:
		// keeps crisp 4K mirror hits while cutting multi-layer glass overdraw cost dramatically.
		const uint glassSteps = min(max((uint)RayParams.x, 1u), 16u);
		const SSR::RayHit hit = SSR::TraceHiZRay(ReflectionDepth, g.positionVS, normalVS, reflect(normalize(g.positionVS), normalVS), roughness, 0.5, false, false, glassSteps, 1);
		[branch] if (!hit.found) return 0.0;
		// The lobe's footprint at the hit, clamped to the lazily built mip count.
		const float maxMip = min(5.0, max(BackgroundLevels - 1.0, 0.0));
		const float mip = clamp(log2(max(roughness * roughness * hit.screenTravelPx * 0.5, 1.0)), 0.0, maxMip);
		return float4(SSR::SanitizeHDR(TranslucencyBackground.SampleLevel(LinearSampler, hit.hitUV, mip).xyz), 1.0) * (hit.confidence * distFade);
	}

	float3 GetEnvironment(Geometry g, Optics o, Texels t)
	{
		const float3 R = reflect(-g.V, g.N);
		const float3 normalVS = FrameBuffer::WorldToView(g.N, false);
		const bool coat = FO4PBR::IsClearCoat(t.material.w);
		const float roughness = coat ? t.environment.y : t.material.x;
		float3 reflection, secondary = 0.0;
		[branch] if (LiveReflections::TryUnifiedLiveCubemap(LinearSampler, -R, g.positionVS, normalVS, roughness, 0.0, reflection))
		{
			// The second lobe's roughness as in the deferred composite: the base below a coat, 0.85 for fibers.
			[branch] if (coat || FO4PBR::IsFuzz(t.material.w))
				secondary = LiveReflections::SampleSecondaryLiveCubemap(LinearSampler, coat ? t.material.x : 0.85);
		}
		else secondary = reflection = FO4SharedData::GetAmbientLinear(R);
		return FO4PBR::EvaluateIndirectSpecular(t.albedo, t.material, t.environment, g.N, g.NdotV, reflection, secondary, 1.0, 1.0,
			GetScreenReflection(g, normalVS, roughness, Max3(o.reflectance)));
	}

	Lighting GetLighting(Material m, Geometry g, Optics o, Texels t, float2 pixel)
	{
		Lighting l = (Lighting)0;
		// An invisible substrate, or one that shines by itself, needs no light.
		const bool substrate = o.opacity * m.coverage > 1.0 / 512.0 && (m.lit > 0.0 || HasFlag(kFlagLit));
		const float2 sides = substrate ? o.sides : 0.0;
		[branch] if (!SharedData::InInterior)
			AddSun(g, t, sides, pixel, l);
#if defined(LIGHT_LIMIT_FIX)
		[branch] if (FO4LightLimitFix::UseClusteredLights())
			AddLamps(g, o, t, sides, pixel, l);
#endif
		[branch] if (substrate)
			l.ambient = GetAmbient(g, sides, m.substrate.baseColor * (1.0 - m.substrate.metallic) * m.substrate.materialAO, o.opacity);
		l.specular += GetEnvironment(g, o, t);
		return l;
	}

	float3 GetSubstrateColor(Material m, Lighting l)
	{
		const float3 albedo = m.substrate.baseColor * (1.0 - m.substrate.metallic);
		float3 unlit = m.unlit;
		// The effect shader's FO4_EFFECT_UNLIT: a lit effect keeps its authored color only under light.
		if (HasFlag(kFlagLit))
			unlit *= saturate(Color::RGBToLuminance(l.diffuse) + Color::RGBToLuminance(l.ambient) / max(Color::RGBToLuminance(albedo), 0.02));
		return lerp(unlit, l.diffuse * albedo + l.ambient, m.lit);
	}

	float GetSceneDistance(float2 uv)
	{
		return length(FO4Forward::Unproject(uv, SharedData::GetDepth(uv)));
	}

	// Standard deviation in radians of the light that passes a rough sheet. UE 5.7 Substrate.ush GetVarianceFromRoughness is
	// the spread below one interface into water, which turns a ray by 1 - 1/1.333 of the facet's slope; glass between air
	// and air turns it by n - 1.
	float GetTransmissionSpread(float roughness)
	{
		const float r2 = roughness * roughness;
		const float variance = saturate(-0.000332564 * roughness - 0.0168059 * r2 + 0.115569 * r2 * roughness - 0.0526336 * r2 * r2);
		return sqrt(variance) * (IndexOfRefraction - 1.0) / (1.0 - 1.0 / 1.333);
	}

	// The lobe around uv in 16 cones. Each finds its own depth, so what touches the glass stays sharp in front of a blurred
	// room, and drops out where it meets something in front of the glass.
	float3 SampleLobe(float2 uv, float spread, float glassDistance)
	{
		static const uint kTaps = 16;
		const float2 renderSize = SharedData::BufferDim.xy * FrameBuffer::DynamicResolutionParams1.xy;
		// Pixels per radian at a background infinitely far behind the glass.
		const float pixels = spread * 0.5 * FrameBuffer::CameraProj[1][1] * renderSize.y;
		const float ownDistance = GetSceneDistance(uv);
		const float ownShare = saturate(1.0 - glassDistance / ownDistance);
		float4 sum = 0.0;
		[loop] for (uint i = 0; i < kTaps; ++i)
		{
			// A disc of uniform density out to 1.73 deviations, each tap half a deviation wide: together one deviation.
			float2 direction;
			sincos(2.3999632 * float(i), direction.y, direction.x);
			direction *= 1.73 * sqrt((float(i) + 0.5) / float(kTaps)) * pixels / renderSize;
			const float distance = GetSceneDistance(saturate(uv + direction * ownShare));
			const float share = distance > glassDistance ? 1.0 - glassDistance / distance : ownShare;
			const float2 tap = saturate(uv + direction * share);
			// A bilinear tap on a box-filtered mip has a deviation of half a texel.
			const float mip = clamp(log2(max(pixels * share, 1.0)), 0.0, BackgroundLevels - 1.0);
			if (GetSceneDistance(tap) > glassDistance)
				sum += float4(TranslucencyBackground.SampleLevel(LinearSampler, tap, mip).xyz, 1.0);
		}
		return sum.w > 0.0 ? sum.xyz / sum.w : TranslucencyBackground.SampleLevel(LinearSampler, uv, 0.0).xyz;
	}

	float3 SampleBackground(float2 uv, float spread, float glassDistance)
	{
		// Half a pixel of blur is none.
		[branch] if (spread * FrameBuffer::CameraProj[1][1] * SharedData::BufferDim.y * FrameBuffer::DynamicResolutionParams1.y < 1.0) return TranslucencyBackground.SampleLevel(LinearSampler, uv, 0.0).xyz;
		return SampleLobe(uv, spread, glassDistance);
	}

	// Where the ray that leaves a solid body meets the scene, on the screen. HDRP's RefractionModelSphere (Refraction.hlsl):
	// the body is locally a ball as thick as itself, and the ray bends at both of its sides.
	// onScreen: 0 where the screen does not hold what the ray sees.
	float2 GetRefractedUV(Geometry g, float2 uv, float index, float thickness, float glassDistance, out float3 ray, out float onScreen)
	{
		const float3 inside = refract(-g.V, g.N, 1.0 / index);
		const float3 exit = g.positionWS - inside * (dot(g.N, inside) * thickness);
		ray = refract(inside, normalize(g.positionWS - g.N * (0.5 * thickness) - exit), index);
		const float3 exitVS = FrameBuffer::WorldToView(exit);
		const float3 rayVS = FrameBuffer::WorldToView(ray, false);
		const float3 viewRay = g.positionVS / glassDistance;

		// The scene's depth along the bent ray: the pixel's own, corrected twice.
		float behind = max(GetSceneDistance(uv) - glassDistance, 0.0);
		float2 bent = uv;
		float3 target = exitVS;
		[loop] for (uint i = 0; i < 3; ++i)
		{
			target = exitVS + rayVS * behind;
			// Differences, because the first-person projection is not the world camera's.
			bent = uv + FrameBuffer::ViewToUV(target) - FrameBuffer::ViewToUV(g.positionVS + viewRay * behind);
			const float2 held = saturate(bent);
			behind = max(dot(FO4Forward::Unproject(held, SharedData::GetDepth(held)) - exitVS, rayVS), 0.0);
		}
		// Fades over the outer tenth of the screen, as screen-space reflections do.
		const float2 edge = saturate(10.0 * min(bent, 1.0 - bent));
		onScreen = target.z > 1.0 && GetSceneDistance(saturate(bent)) > glassDistance ? edge.x * edge.y : 0.0;
		return bent;
	}

	// The background seen through the body over the framebuffer's own pixel: the framebuffer's factor and what a factor
	// alone cannot reach (a bright spot bent onto black). Factors keep whatever was drawn since the copy.
	void SeeThrough(Material m, Geometry g, float4 position, out float3 factor, out float3 remainder)
	{
		// Cap factor at 1.0 so overlapping glass layers (e.g. Pass 2 front wall over Pass 1 back wall)
		// never amplify the earlier glass layer's specular highlight over dark backgrounds, while remaining
		// mathematically exact for single layers (FB_old == own => (seen - own) + 1.0 * own == seen).
		static const float kMaxFactor = 1.0;
		const float2 uv = FO4Forward::ScreenUV(position.xyz);
		const float glassDistance = max(length(g.positionVS), 1e-3);
		const float spread = GetTransmissionSpread(m.glassRoughness);
		const bool solid = Model == kModelSolid;
		// KHR_materials_dispersion: the index over the visible spectrum, red to blue.
		const float halfSpread = (IndexOfRefraction - 1.0) * 0.025 * Dispersion;
		const uint rays = solid && halfSpread > 0.0 ? 3 : 1;
		float3 seen = 0.0;
		[loop] for (uint i = 0; i < rays; ++i)
		{
			float2 bent = uv;
			float3 ray = 0.0;
			float onScreen = 1.0;
			[branch] if (solid)
				bent = GetRefractedUV(g, uv, max(IndexOfRefraction + (rays == 3 ? float(i) - 1.0 : 0.0) * halfSpread, 1.0), max(Thickness * m.thickness, 1e-3), glassDistance, ray, onScreen);
			float3 color = 0.0;
			[branch] if (onScreen > 0.0)
				color = SampleBackground(bent, spread, glassDistance) * onScreen;
			[branch] if (onScreen < 1.0)
				color += LiveReflections::SampleLiveCubemap(LinearSampler, ray, m.substrate.roughness) * (1.0 - onScreen);
			seen += color * (rays == 3 ? float3(i == 0, i == 1, i == 2) : 1.0);
		}
		const float3 own = TranslucencyBackground.Load(int3(int2(position.xy), 0)).xyz;
		factor = clamp(seen / max(own, 1e-4), 0.0, kMaxFactor);
		remainder = max(seen - own * kMaxFactor, 0.0);
	}

	// fog: color and share between the camera and the surface.
	void Shade(Material m, Geometry g, float4 position, float4 fog, out float4 color, out float4 transmittance)
	{
		Texels t;
		const Optics o = GetOptics(m, g, t);
		// Second pass of kModelSolid (CullFront): internal reflection & total internal reflection (TIR) off the far inner wall,
		// attenuated by front entry/exit Fresnel throughput and Beer-Lambert body transmittance. Added cleanly over Pass 1.
		[branch] if (HasFlag(kFlagSolidBackPass))
		{
			const Lighting l = GetLighting(m, g, o, t, position.xy);
			const float cosI = g.NdotV;
			const float sin2T = (IndexOfRefraction * IndexOfRefraction) * max(1.0 - cosI * cosI, 0.0);
			const float f0 = FO4PBR::DecodeDielectricF0(t.environment.x);
			const float tirFactor = smoothstep(0.88, 1.02, sin2T);
			// Internal bounce weight: base Fresnel already inside l.specular; amplify smoothly toward 1.0 in TIR ring,
			// attenuated by front-surface entry+exit transmission (1 - F0)^2 and glass body absorption.
			const float baseR = max(FO4PBR::EvaluateEnvBRDF(t.material.x, cosI, f0.xxx).x, 0.04);
			const float internalBoost = lerp(1.0, min(1.0 / baseR, 8.0), tirFactor);
			const float frontThroughput = (1.0 - f0) * (1.0 - f0);
			const float3 bodyAtten = pow(max(m.transmittance, 1e-3), max(cosI, 0.25)) * (1.0 - o.opacity);
			const float3 inner = l.specular * (internalBoost * frontThroughput * 0.65) * bodyAtten * (1.0 - fog.a);
			color = float4(inner * m.coverage, 0.0);
			transmittance = float4(1.0, 1.0, 1.0, 1.0);
			return;
		}
		const Lighting l = GetLighting(m, g, o, t, position.xy);
		const float3 surface = (GetSubstrateColor(m, l) * (1.0 - o.reflectance) + l.scatter) * o.opacity + l.specular * o.specular;
		// The framebuffer already holds the fog in front of the surface for the share that passes.
		float3 through = o.transmittance;
		color = float4(surface * (1.0 - fog.a) + fog.rgb * fog.a * (1.0 - through), o.opacity);
		// TranslucencyBackground is captured before the first-person pass renders, so opaque first-person weapon
		// housings behind a lens are absent from it; skip SeeThrough on first-person draws to prevent world bleed-through.
		[branch] if (HasFlag(kFlagSeeThrough) && !g.firstPerson)
		{
			float3 factor, remainder;
			SeeThrough(m, g, position, factor, remainder);
			color.rgb += through * remainder;
			through *= factor;
		}
		[branch] if (HasFlag(kFlagDebugModel | kFlagDebugSource))
		{
			static const float3 kHues[6] = { float3(1.0, 1.0, 1.0), float3(0.1, 0.4, 1.0), float3(0.1, 1.0, 0.2), float3(1.0, 0.2, 0.1), float3(1.0, 0.8, 0.1), float3(0.9, 0.2, 0.9) };
			const uint source = HasFlag(kFlagSidecar) ? 4 : (HasFlag(kFlagPbrTexture) ? 2 : 1);
			color = float4(kHues[HasFlag(kFlagDebugSource) ? source : Model] * (0.25 + o.reflectance), 1.0);
			through = 0.35;
		}
		color *= m.coverage;
		transmittance = float4(lerp(1.0, through, m.coverage), 1.0);
	}
}
#endif
