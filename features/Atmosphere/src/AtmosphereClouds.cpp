// Sky & Atmosphere: the cloud stack, the volumetric clouds' frame and the cloud shadow map.

#include "Atmosphere.h"
#include "AtmosphereInternal.h"

#include "CloudDeck.h"
#include "Render/Annotation.h"
#include "Render/Engine.h"
#include "Render/FrameBuffer.h"
#include "Render/FrameProfiler.h"
#include "Render/RenderExtents.h"
#include "Render/RendererContext.h"
#include "Render/SharedData.h"
#include "Render/SubstrateSlots.h"
#include "World/Weather/Core.h"

#include <d3d11.h>

#include <algorithm>
#include <cmath>

namespace cs::features
{
	using namespace atmosphere::detail;

	namespace
	{
		namespace at = atmosphere;

		float WrapPeriod(float a_value, float a_period) noexcept
		{
			const float wrapped = std::fmod(a_value, a_period);
			return wrapped < 0.0f ? wrapped + a_period : wrapped;
		}

		// Maps Description coverage (0..1) to volumetric cloud FinalDensity (0..2.05) via measured oblique sky-dome visible-cloud
		// fraction (elevation 8..45 deg, tau > 0.22) on the 3D formation volume + cloud profile LUT + 128^3 cellular volume.
		float VolumeDensityFromCoverage(float a_coverage) noexcept
		{
			const float c = std::clamp(a_coverage, 0.0f, 1.0f);
			if (c <= 1e-4f)
				return 0.0f;
			static constexpr std::array<std::pair<float, float>, 12> kKnots{ { { 0.00f, 0.000f }, { 0.02f, 0.720f }, { 0.06f, 0.850f },
				{ 0.10f, 0.950f }, { 0.16f, 1.050f }, { 0.24f, 1.150f }, { 0.37f, 1.250f }, { 0.48f, 1.350f }, { 0.68f, 1.500f },
				{ 0.84f, 1.650f }, { 0.93f, 1.800f }, { 1.00f, 2.050f } } };
			for (std::size_t i = 1; i < kKnots.size(); ++i) {
				if (c <= kKnots[i].first) {
					const float t = (c - kKnots[i - 1].first) / (std::max)(kKnots[i].first - kKnots[i - 1].first, 1e-5f);
					return std::lerp(kKnots[i - 1].second, kKnots[i].second, t);
				}
			}
			return kKnots.back().second;
		}

		// Whether the moon's billboard can reach the main view this frame: its direction inside the view, with three disc
		// radii of margin for the quad's glow (at least 0.03 radians; the game's disc is about 0.028). Its mask is what
		// the clouds' depth copy is for.
		bool MoonInView(const DirectX::XMFLOAT3& a_direction, float a_radius)
		{
			const auto camera = cs::engine::GetCapturedWorldCameraRecord();
			if (!camera)
				return true;
			const auto clip = DirectX::XMVector4Transform(DirectX::XMVectorSet(a_direction.x, a_direction.y, a_direction.z, 0.0f), DirectX::XMLoadFloat4x4(&camera->ViewProjection));
			const float w = DirectX::XMVectorGetW(clip);
			if (!(w > 0.0f))
				return false;
			const float margin = 1.0f + 3.0f * (std::max)(a_radius, 0.03f) * (std::max)(std::abs(camera->Projection._11), std::abs(camera->Projection._22));
			return std::abs(DirectX::XMVectorGetX(clip) / w) <= margin && std::abs(DirectX::XMVectorGetY(clip) / w) <= margin;
		}
	}

	// Builds this frame's volumetric cloud inputs once (advancing wind and 3D cloud phase state), shared by BeerShadowMap and Trace.
	std::optional<atmosphere::CloudFrameInputs> Atmosphere::PrepareCloudInputs(UINT& a_width, UINT& a_height)
	{
		a_width = 0;
		a_height = 0;
		if (!_volumetricClouds)
			return std::nullopt;
		auto* context = cs::engine::GetImmediateContext();
		auto* texture = cs::engine::GetRenderTargetTexture(RE::BSGraphics::RenderTargetID::kMain);
		const auto camera = cs::engine::GetCapturedWorldCameraRecord();
		if (!_settings.volumetricClouds || !_produced.load(std::memory_order_acquire) || _inputs.interior || !_transmittance || !_ambient || !context || !texture || !camera) {
			_volumetricClouds->Invalidate();
			_cloudLayersReplaced.store(0.0f, std::memory_order_relaxed);
			return std::nullopt;
		}
		const auto* timer = RE::BSTimer::GetSingleton();
		const float delta = timer ? (std::max)(timer->realTimeDelta, 0.0f) : 0.0f;
		// The description's wind at the clouds' base, blended through the transition. The map shifts against the wind, so
		// the clouds drift with it; wrapped to the map's tile.
		// Fixed horizontal reference scale (1.4 km standard cumulus base / 0.6 km reference base) keeps cloud
		// horizontal map coordinates stationary across weather transitions when LowBase changes (no sky "zooming"),
		// while LowBase and LowThickness still independently move cloud altitude and thickness.
		constexpr float kCloudReferenceScale = 1.4f / 0.6f;
		const float evolution = std::clamp(_settings.cloudEvolution, 0.0f, 3.0f);
		const auto dynamic = cs::weather::CurrentDynamicState();
		{
			const auto description = cs::weather::CurrentDescription();
			float speed10m = description.windSpeed;
			float windDeg = description.windDirection;
			float effectiveEvolution = evolution;
			if (_settings.windGusts) {
				const float strength = std::clamp(_settings.windGustStrength, 0.0f, 3.0f);
				speed10m = (std::max)(std::lerp(description.windSpeed, dynamic.effectiveWindSpeed, strength), 0.0f);
				const float turn = std::fmod(dynamic.effectiveWindDirection - description.windDirection + 540.0f, 360.0f) - 180.0f;
				windDeg = description.windDirection + turn * (std::min)(strength, 1.0f);
				// Estimate: +35% convective roll surge at peak storm gusts (Wieringa 1973 gust factor modulation).
				effectiveEvolution = evolution * (1.0f + 0.35f * dynamic.gustFactor * (std::min)(strength, 2.0f));
			}
			auto windDesc = description;
			windDesc.windSpeed = speed10m;
			const float speed = cs::weather::WindAt(windDesc, description.lowBase) * 0.001f;  // km/s
			const float angle = windDeg * (kPi / 180.0f);
			// Wrap sheet drift to 256 km (8 * 32 km = full period of SheetFields, 32 km weather map, 8 km high & 6.4 km middle tiles).
			_cloudWindX = WrapPeriod(_cloudWindX - std::sin(angle) * speed * delta, 256.0f);
			_cloudWindY = WrapPeriod(_cloudWindY - std::cos(angle) * speed * delta, 256.0f);
			// 3D volumetric cloud dynamics: horizontal drift in
			// normalized tile units, formation-volume Z-evolution at ratio 0.35 of horizontal tile drift,
			// and cellular vertical convection roll at 0.25 of horizontal displacement (minimum gentle drift 6 m/s),
			// scaled by CloudEvolution.
			// Wrap horizontal UV to 351.0 = exact common period of FormationVolume (1.0), 3DCells_128 (0.1), and
			// Macro Variation (1.3 * 1.35 = 1.755 = 351/200) so long sessions never pop macro coverage waves.
			const float cloudSpeed = (std::max)(speed, 0.006f);
			const float dDist = cloudSpeed * delta;
			const float dUV = dDist / (12.0f * kCloudReferenceScale);
			_cloudPosX = WrapPeriod(_cloudPosX - std::sin(angle) * dUV, 351.0f);
			_cloudPosY = WrapPeriod(_cloudPosY - std::cos(angle) * dUV, 351.0f);
			_cloudEvolutionZ = WrapPeriod(_cloudEvolutionZ + 0.35f * dUV * effectiveEvolution, 1.0f);
			_cloudVerticalUV = WrapPeriod(_cloudVerticalUV - (0.25f * dDist * effectiveEvolution) / (0.696f * kCloudReferenceScale), 1.0f);
			// Frozen for comparisons: the same clouds in every capture.
			if (_settings.cloudFreeze) {
				_cloudWindX = 0.0f;
				_cloudWindY = 0.0f;
				_cloudPosX = 0.0f;
				_cloudPosY = 0.0f;
				_cloudEvolutionZ = 0.0f;
				_cloudVerticalUV = 0.0f;
			}
		}
		D3D11_TEXTURE2D_DESC desc{};
		texture->GetDesc(&desc);
		const auto render = cs::render::GetRenderResolution().render;
		a_width = render.width > 0u ? (std::min)(render.width, desc.Width) : desc.Width;
		a_height = render.height > 0u ? (std::min)(render.height, desc.Height) : desc.Height;
		const auto origin = cs::engine::CameraWorldOrigin(*camera);
		atmosphere::CloudFrameInputs inputs;
		inputs.coverage = std::clamp(_inputs.cloudCoverage * _settings.cloudCoverage, 0.0f, 1.0f);
		inputs.type = _inputs.cloudType;
		inputs.extinction = _inputs.cloudDensity;
		// Weathers that keep their authored layers (keep_layers) fade the clouds out, and with them what the clouds hide.
		// The fog's distance no longer counts: NAC brings it closer at night, which faded NAC_HalfClear's night clouds to 41
		// percent, the stars, the moon and its 2D layers showing through them (2026-12-03).
		inputs.opacity = 1.0f - std::clamp(_inputs.keptSkyBlend, 0.0f, 1.0f);
		inputs.bottom = _inputs.cloudBase;
		inputs.top = _inputs.cloudBase + _inputs.cloudThickness;
		inputs.planetRadius = kBottomRadius;
		inputs.maxDistance = _settings.cloudDistance;
		inputs.cameraX = origin.x * kUnitsToKm;
		inputs.cameraY = origin.y * kUnitsToKm;
		inputs.cameraZ = origin.z * kUnitsToKm;
		inputs.windX = _cloudWindX;
		inputs.windY = _cloudWindY;
		inputs.steps = static_cast<float>(_settings.cloudSteps);
		inputs.ambient = _settings.cloudAmbient;
		inputs.multipleScattering = _settings.cloudMultipleScattering;
		inputs.noiseBlur = _settings.cloudNoiseBlur;
		inputs.midTexture = static_cast<float>((std::min)(_settings.cloudMidTexture, 3u));
		inputs.highShading = _settings.cloudHighShading;
		inputs.generaShare = _inputs.cloudGeneraShare;
		inputs.generaDepth = _inputs.cloudGeneraDepth;
		inputs.generaPristine = _inputs.cloudGeneraPristine;
		inputs.generaTexture = { _settings.cloudAltostratusTexture, _settings.cloudCirrusTexture, _settings.cloudCirrostratusTexture, _settings.cloudCirrocumulusTexture };
		inputs.accumulation = std::clamp(_settings.cloudAccumulation, 0.0f, 0.95f);
		inputs.fullResolution = _settings.cloudResolution != 0;
		inputs.capture = _settings.cloudCapture;
		inputs.groundBounce = _settings.groundAlbedo;
		inputs.lightErosion = _settings.cloudLightErosion;
		inputs.skyDirection = _settings.cloudSkyDirection;
		inputs.deepTint = _settings.cloudDeepTint;
		inputs.particulateTint = _inputs.cloudTint;
		inputs.lowSunShadows = _inputs.groundSunFromModel || _inputs.groundMoonFromModel;
		inputs.lightSamples = static_cast<float>(std::clamp(_settings.cloudLightSamples, 3u, 12u));
		inputs.lightStep = std::clamp(_settings.cloudLightStep, 0.01f, 0.2f);
		inputs.debugView = static_cast<float>((std::min)(_settings.cloudDebugView, 6u));
		inputs.ambientAO = std::clamp(_settings.cloudAmbientAO, 0.0f, 1.0f);
		inputs.volumeScale = kCloudReferenceScale;
		inputs.volumeDensity = VolumeDensityFromCoverage(inputs.coverage);
		inputs.volumeErosion = std::clamp(_settings.cloudErosion, 0.1f, 2.0f);
		inputs.volumeWisps = std::clamp(_settings.cloudWisps, 0.0f, 0.6f);
		inputs.volumeFloorVariation = std::clamp(_settings.cloudFloorVariation, 0.0f, 2.5f);
		inputs.volumeMacroVariation = std::clamp(_settings.cloudMacroVariation, 0.0f, 0.5f);
		inputs.volumePosX = _cloudPosX;
		inputs.volumePosY = _cloudPosY;
		inputs.volumeEvolutionZ = _cloudEvolutionZ;
		inputs.volumeVerticalUV = _cloudVerticalUV;
		// Jendersie and d'Eon 2023 for 20 um droplets (native diffraction g = 0.9946), softened for the 0.53 deg solar
		// disc and quarter-res cloud trace stability to g = 0.975 (1.1 deg HWHM, ~8.5 trace texels at 4K: zero fireflies
		// while preserving the physical forward diffraction peak within 0.5-3 deg of the sun).
		inputs.phase[0] = 0.975f;
		inputs.phase[1] = 0.5938f;
		inputs.phase[2] = 27.11f;
		inputs.phase[3] = atmosphere::deck::kDropletPeakFree;
		// The forward peak lights as the beam does (W3.6 step 3a): the beam crosses the share outside the peak.
		inputs.beamShare = atmosphere::deck::kDropletPeakFree;
		// The clouds' own counter: the froxels' only advances while the volumetric light runs.
		inputs.frame = _cloudFrame++;
		inputs.lightningEnabled = _settings.cloudLightning;
		inputs.lightningActive = _settings.cloudLightning && dynamic.lightningActive && dynamic.lightningPulse > 0.0f;
		inputs.lightningStrikeId = dynamic.lightningStrikeId;
		return inputs;
	}

	// The volumetric clouds' frame: the weather's coverage and type, the layer from the settings, the wind's drift.
	void Atmosphere::RenderClouds(const atmosphere::CloudFrameInputs* a_prepared, UINT a_width, UINT a_height)
	{
		if (!_volumetricClouds)
			return;
		auto* context = cs::engine::GetImmediateContext();
		if (!context)
			return;
		std::optional<atmosphere::CloudFrameInputs> owned;
		const atmosphere::CloudFrameInputs* inputs = a_prepared;
		UINT width = a_width, height = a_height;
		if (!inputs) {
			owned = PrepareCloudInputs(width, height);
			if (!owned)
				return;
			inputs = &*owned;
		}
		const auto consumers = GetConsumerViews(false);
		const atmosphere::CloudAtmosphereViews views{ .transmittance = _transmittance->srv.get(),
			.ambient = _ambient->srv.get(),
			.skyView = consumers.sky[1],
			.aerial = consumers.sky[2],
			.froxel = consumers.froxel[0],
			.skyFog = consumers.froxel[1],
			.farFog = consumers.shafts[0],
			.skyShadow = consumers.shafts[1] };
		const bool traced = _volumetricClouds->Trace(context, *inputs, views, width, height);
		// The moon's mask writes depth just short of 1 over its disc; while it cannot be on screen, the depth as drawn tells
		// the composite the surfaces alone (the copy costs 0.07 ms at 4K).
		if (traced && _inputs.moonVisible && MoonInView(_inputs.moonDir, _inputs.moonRadius))
			_volumetricClouds->SnapshotDepth(context);
		// Only hide vanilla 2D cloud layers when volumetric cloud volume assets actually loaded (graceful fallback!).
		const bool volumesReady = _volumetricClouds->HasCloudVolumes();
		_cloudLayersReplaced.store(traced && volumesReady && _settings.cloudReplaceLayers ? inputs->opacity : 0.0f, std::memory_order_relaxed);
	}

	// Builds the light-space orthographic 3-channel Beer Shadow Map (UE 5.6 VolumetricCloud.usf) snapped to integer
	// light-space texels so walking does not shimmer shaft edges.
	void Atmosphere::UpdateBeerShadowMap(ID3D11DeviceContext* a_context, const atmosphere::CloudFrameInputs* a_inputs)
	{
		_bsmValid = false;
		if (!_beerShadowCB)
			return;
		const auto& sunRow = _params[ATMOSPHERE_ROW_SKY_SUN];
		const float sunLen = std::sqrt(sunRow.x * sunRow.x + sunRow.y * sunRow.y + sunRow.z * sunRow.z);
		const bool canCast = _settings.cloudShadows && !_inputs.interior && _volumetricClouds && a_inputs && a_inputs->opacity > 0.0f &&
		                     sunLen > 0.5f && (sunRow.z / sunLen) > 0.005f;
		auto* device = cs::engine::GetDevice();
		if (!canCast || !device || !EnsureShaftResources(device)) {
			_bsmCached = false;
			_beerShadowCB->Update(BeerShadowCB{});
			return;
		}
		const DirectX::XMFLOAT3 L{ sunRow.x / sunLen, sunRow.y / sunLen, sunRow.z / sunLen };
		const DirectX::XMFLOAT3 refUp = std::abs(L.z) < 0.99f ? DirectX::XMFLOAT3{ 0.0f, 0.0f, 1.0f } : DirectX::XMFLOAT3{ 0.0f, 1.0f, 0.0f };
		// Right = normalize(cross(refUp, L)), Up = cross(L, Right).
		DirectX::XMFLOAT3 R{ refUp.y * L.z - refUp.z * L.y, refUp.z * L.x - refUp.x * L.z, refUp.x * L.y - refUp.y * L.x };
		const float rLen = std::sqrt(R.x * R.x + R.y * R.y + R.z * R.z);
		R = { R.x / rLen, R.y / rLen, R.z / rLen };
		const DirectX::XMFLOAT3 U{ L.y * R.z - L.z * R.y, L.z * R.x - L.x * R.z, L.x * R.y - L.y * R.x };
		const DirectX::XMFLOAT3 camKm{ a_inputs->cameraX, a_inputs->cameraY, (std::max)(a_inputs->cameraZ, 0.0f) };
		const float texel = kBsmExtentKm / static_cast<float>(kBsmSize);
		const float camR = Dot(camKm, R), camU = Dot(camKm, U);
		const std::int32_t texelR = static_cast<std::int32_t>(std::lround(camR / texel));
		const std::int32_t texelU = static_cast<std::int32_t>(std::lround(camU / texel));
		const float dR = static_cast<float>(texelR) * texel - camR;
		const float dU = static_cast<float>(texelU) * texel - camU;
		const BeerShadowCB cb{
			.anchor = { R.x * dR + U.x * dU, R.y * dR + U.y * dU, R.z * dR + U.z * dU, kBsmNearDistKm },
			.right = { R.x, R.y, R.z, kBsmExtentKm },
			.up = { U.x, U.y, U.z, static_cast<float>(kBsmSize) },
			.light = { L.x, L.y, L.z, kBsmFarDepthKm }
		};
		_beerShadowCB->Update(cb);

		// Each BSM texel spans 125 m (64 km / 512) and clouds drift ~0.002 texels/frame at 60 Hz.
		// Reuse the previous frame's BeerShadowMap on alternate frames whenever texel origin, sun direction,
		// weather opacity, and cloud coverage are unchanged (immediate refresh on any move/time/weather jump).
		const float sunDot = L.x * _bsmLastSun.x + L.y * _bsmLastSun.y + L.z * _bsmLastSun.z;
		const bool bsmSameState =
			_bsmCached &&
			_snapFrames == 0u &&
			texelR == _bsmLastTexelR &&
			texelU == _bsmLastTexelU &&
			sunDot > 0.999995f &&
			std::abs(a_inputs->opacity - _bsmLastOpacity) < 0.005f &&
			std::abs(a_inputs->coverage - _bsmLastCoverage) < 0.005f &&
			_bsmAgeFrames < 1u;
		if (bsmSameState) {
			++_bsmAgeFrames;
			_bsmValid = true;
			cs::render::profiling::MarkPassSkipped("Atmosphere::BeerShadowMap");
			return;
		}

		_bsmValid = _volumetricClouds->RenderBeerShadowMap(a_context, *a_inputs, _beerShadowCB->CB(), _beerShadowMap->uav.get(), kBsmSize);
		if (!_bsmValid) {
			_bsmCached = false;
			_beerShadowCB->Update(BeerShadowCB{});
		} else {
			_bsmCached = true;
			_bsmLastTexelR = texelR;
			_bsmLastTexelU = texelU;
			_bsmLastSun = L;
			_bsmLastOpacity = a_inputs->opacity;
			_bsmLastCoverage = a_inputs->coverage;
			_bsmAgeFrames = 0u;
		}
	}
}
