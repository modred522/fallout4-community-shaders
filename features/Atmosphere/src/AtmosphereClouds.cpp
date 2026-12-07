// Sky & Atmosphere: the cloud stack, the volumetric clouds' frame and the cloud shadow map.

#include "Atmosphere.h"
#include "AtmosphereInternal.h"

#include "CloudDeck.h"
#include "CloudShadows.h"
#include "Render/Annotation.h"
#include "Render/Engine.h"
#include "Render/FrameBuffer.h"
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

	// The volumetric clouds' frame: the weather's coverage and type, the layer from the settings, the wind's drift.
	void Atmosphere::RenderClouds()
	{
		if (!_volumetricClouds)
			return;
		auto* context = cs::engine::GetImmediateContext();
		auto* texture = cs::engine::GetRenderTargetTexture(RE::BSGraphics::RenderTargetID::kMain);
		const auto camera = cs::engine::GetCapturedWorldCameraRecord();
		if (!_settings.volumetricClouds || !_produced.load(std::memory_order_acquire) || _inputs.interior || !_transmittance || !_ambient || !context || !texture || !camera) {
			_volumetricClouds->Invalidate();
			_cloudLayersReplaced.store(0.0f, std::memory_order_relaxed);
			return;
		}
		const auto* timer = RE::BSTimer::GetSingleton();
		const float delta = timer ? (std::max)(timer->realTimeDelta, 0.0f) : 0.0f;
		// The description's wind at the clouds' base, blended through the transition. The map shifts against the wind, so
		// the clouds drift with it; wrapped to the map's tile.
		{
			const auto description = cs::weather::CurrentDescription();
			const float speed = cs::weather::WindAt(description, description.lowBase) * 0.001f;  // km/s
			const float angle = description.windDirection * (kPi / 180.0f);
			_cloudWindX = std::fmod(_cloudWindX - std::sin(angle) * speed * delta, 32.0f);
			_cloudWindY = std::fmod(_cloudWindY - std::cos(angle) * speed * delta, 32.0f);
			// Frozen for comparisons: the same clouds in every capture.
			if (_settings.cloudFreeze) {
				_cloudWindX = 0.0f;
				_cloudWindY = 0.0f;
			}
		}
		D3D11_TEXTURE2D_DESC desc{};
		texture->GetDesc(&desc);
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
		inputs.shapePeriod = _settings.cloudShapeSize;
		inputs.detailPeriod = _settings.cloudDetailSize;
		inputs.detailErosion = _settings.cloudDetail;
		inputs.steps = static_cast<float>(_settings.cloudSteps);
		inputs.ambient = _settings.cloudAmbient;
		inputs.multipleScattering = _settings.cloudMultipleScattering;
		inputs.noiseBlur = _settings.cloudNoiseBlur;
		inputs.bodies = _settings.cloudBodies;
		inputs.bodyFill = _settings.cloudBodyFill;
		inputs.bodyTop = _settings.cloudBodyTop;
		inputs.fragments = _settings.cloudFragments;
		inputs.typeProfiles = _settings.cloudTypeProfiles;
		// The high layers go with the cloud bodies (reviewed with them; the smooth field's default look keeps none).
		const bool highLayers = _settings.cloudBodies > 0.5f;
		inputs.sheets = highLayers;
		inputs.midTexture = static_cast<float>((std::min)(_settings.cloudMidTexture, 3u));
		inputs.highShading = _settings.cloudHighShading;
		inputs.generaShare = _inputs.cloudGeneraShare;
		inputs.generaDepth = _inputs.cloudGeneraDepth;
		inputs.generaPristine = _inputs.cloudGeneraPristine;
		inputs.generaTexture = { _settings.cloudAltostratusTexture, _settings.cloudCirrusTexture, _settings.cloudCirrostratusTexture, _settings.cloudCirrocumulusTexture };
		inputs.accumulation = std::clamp(_settings.cloudAccumulation, 0.0f, 0.95f);
		inputs.fullResolution = _settings.cloudResolution != 0;
		inputs.capture = _settings.cloudCapture;
		inputs.curl = _settings.cloudCurl;
		inputs.penetration = _settings.cloudPenetration;
		inputs.skyOcclusion = _settings.cloudSkyOcclusion;
		inputs.groundBounce = _settings.groundAlbedo;
		inputs.powder = _settings.cloudPowder;
		inputs.shapeNoise = _settings.cloudShapeNoise;
		inputs.coverageFraction = _settings.cloudCoverageFraction;
		inputs.edgeErosion = _settings.cloudEdgeErosion;
		inputs.noiseOutline = _settings.cloudNoiseOutline;
		inputs.densityCurve = _settings.cloudDensityCurve;
		inputs.hdrpReplica = _settings.cloudHdrpReplica;
		inputs.detailFine = _settings.cloudDetailFine;
		inputs.lightErosion = _settings.cloudLightErosion;
		inputs.skyDirection = _settings.cloudSkyDirection;
		inputs.edgeSharpness = _settings.cloudEdgeSharpness;
		inputs.deepTint = _settings.cloudDeepTint;
		inputs.lowSunShadows = _inputs.groundSunFromModel || _inputs.groundMoonFromModel;
		inputs.cloudCellSize = _settings.fixCloudCellSize;
		inputs.lightSamples = static_cast<float>(std::clamp(_settings.cloudLightSamples, 3u, 12u));
		inputs.lightStep = std::clamp(_settings.cloudLightStep, 0.01f, 0.2f);
		inputs.debugView = static_cast<float>((std::min)(_settings.cloudDebugView, 4u));
		{
			const float hour = _inputs.gameHour;
			if (_settings.convectionFromSun) {
				// The ground's heating (weather framework W4.2): the sun's height over the climate's day, its sunrise and sunset
				// in the middle of the windows (where the sky's sun crosses the horizon, UpdateInputs), an hour and a half late:
				// fair-weather cumulus cover peaks near 14:00 CST where the sun stands highest near 12:30 (Berg and Kassianov
				// 2008, ARM SGP). 0.35 at night, the old curve's (an estimate); times the weather's convection.
				constexpr float kLag = 1.5f;
				const float sunrise = 0.5f * (_inputs.sunriseBegin + _inputs.sunriseEnd);
				const float sunset = 0.5f * (_inputs.sunsetBegin + _inputs.sunsetEnd);
				const float day = std::clamp((hour - kLag - sunrise) / (std::max)(sunset - sunrise, 1.0f), 0.0f, 1.0f);
				inputs.convection = (0.35f + 0.65f * std::sin(kPi * day)) * _inputs.cloudConvection;
			} else {
				// Fair-weather convection over the day: cumulus grow from late morning, peak in the afternoon and flatten
				// toward evening (0.35 at night, about 0.5 at 9:00, 1 from 14:00 to 16:00, about 0.55 at 18:45).
				const float rise = SmoothStep(7.0f, 14.0f, hour);
				const float fall = 1.0f - SmoothStep(16.0f, 20.5f, hour);
				inputs.convection = 0.35f + 0.65f * rise * fall;
			}
		}
		// What the precipitation does to the base (weather framework W4.4, CloudDeck.h PrecipitationBase): the deck's base
		// ramp (in the layer's height fraction), how far below the base the fragments' band reaches (km) and their coverage.
		if (_settings.precipitationClouds) {
			const auto shape = atmosphere::deck::PrecipitationBase(_inputs.precipitation);
			const float layer = (std::max)(inputs.top - inputs.bottom, 0.1f);
			inputs.baseRamp = shape.ramp / layer;
			inputs.fragmentBand = shape.band;
			inputs.fragmentCoverage = shape.fragments;
		}
		// The stratocumulus elements (weather framework W4.3): their spacing, rolls and the wind they line up with.
		if (_settings.stratocumulusCells) {
			inputs.cellSize = std::clamp(_inputs.cloudCellSize, 0.1f, 3.0f);
			inputs.rolls = std::clamp(_inputs.cloudRolls, 0.0f, 1.0f);
			const float angle = _inputs.windDirection * (kPi / 180.0f);
			inputs.windDirX = std::sin(angle);
			inputs.windDirY = std::cos(angle);
		}
		// The 2D layers' coverage only while they stay: replaced, Cloud Shadows' cube holds the volumetric layer's own
		// occlusion, and following it fed the coverage back on itself.
		inputs.layerPull = _settings.cloudReplaceLayers ? 0.0f : _settings.cloudLayerPull;
		// Jendersie and d'Eon 2023 for 20 um droplets; the diffraction lobe's g (0.995) is held to 0.9: its spike lies
		// inside the sun's disc, which a point light would turn into fireflies.
		inputs.phase[0] = 0.9f;
		inputs.phase[1] = 0.5938f;
		inputs.phase[2] = 27.11f;
		inputs.phase[3] = atmosphere::deck::kDropletPeakFree;
		// The forward peak lights as the beam does (W3.6 step 3a): the beam crosses the share outside the peak.
		inputs.beamShare = atmosphere::deck::kDropletPeakFree;
		// The clouds' own counter: the froxels' only advances while the volumetric light runs.
		inputs.frame = _cloudFrame++;
		const auto consumers = GetConsumerViews(false);
		const atmosphere::CloudAtmosphereViews views{ .transmittance = _transmittance->srv.get(),
			.ambient = _ambient->srv.get(),
			.skyView = consumers.sky[1],
			.aerial = consumers.sky[2],
			.froxel = consumers.froxel[0],
			.skyFog = consumers.froxel[1],
			.layerOcclusion = CloudShadows::GetSingleton()->GetOcclusionSRV() };
		const bool traced = _volumetricClouds->Trace(context, inputs, views, desc.Width, desc.Height);
		// The moon's mask writes depth just short of 1 over its disc; while it cannot be on screen, the depth as drawn tells
		// the composite the surfaces alone (the copy costs 0.07 ms at 4K).
		if (traced && _inputs.moonVisible && MoonInView(_inputs.moonDir, _inputs.moonRadius))
			_volumetricClouds->SnapshotDepth(context);
		_cloudLayersReplaced.store(traced && _settings.cloudReplaceLayers ? inputs.opacity : 0.0f, std::memory_order_relaxed);
	}

	// The map follows the camera on a grid of 1/16 of its extent; a move redraws it whole, otherwise the provider
	// refreshes one slice a frame (the clouds drift and the sun moves slowly).
	void Atmosphere::UpdateCloudMap(ID3D11DeviceContext* a_context)
	{
		// The volumetric clouds write the map when they traced this frame; the 2D layers' provider otherwise.
		const bool volumetric = _volumetricClouds && _volumetricClouds->Traced();
		if (volumetric != _cloudMapVolumetric) {
			_cloudMapVolumetric = volumetric;
			_cloudMapValid = false;
		}
		if (!_settings.cloudShadows || _inputs.interior || !_cloudMap || (!volumetric && (!_cloudProvider || !_cloudProvider->Available()))) {
			_cloudMapReady.store(false, std::memory_order_release);
			_cloudMapValid = false;
			return;
		}
		const auto camera = cs::engine::GetCapturedWorldCameraRecord();
		if (!camera)
			return;
		const auto origin = cs::engine::CameraWorldOrigin(*camera);
		const float snap = kCloudMapExtent / 16.0f;
		const float originX = std::round(origin.x / snap) * snap;
		const float originY = std::round(origin.y / snap) * snap;
		const bool moved = !_cloudMapValid || originX != _cloudOriginX || originY != _cloudOriginY;
		_cloudTask.slices = volumetric ? 4u : (std::max)(_cloudProvider->ShadowSlices(), 1u);
		if (moved)
			at::FrameScheduler::Invalidate(_cloudTask);
		if (!_scheduler.Due(_cloudTask))
			return;
		const atmosphere::CloudMapView view{ .uav = _cloudMap->uav.get(), .size = kCloudMapSize, .originX = originX, .originY = originY, .extent = kCloudMapExtent, .cameraX = origin.x, .cameraY = origin.y, .sunX = _params[ATMOSPHERE_ROW_SKY_SUN].x, .sunY = _params[ATMOSPHERE_ROW_SKY_SUN].y, .sunZ = _params[ATMOSPHERE_ROW_SKY_SUN].z };
		cs::engine::ComputeOMScope scope(a_context, 1, 1, 1, 1);
		cs::render::annotation::ScopedEvent event("Atmosphere::CloudShadowMap");
		const UINT rowsPerSlice = Groups(kCloudMapSize, _cloudTask.slices);
		if (moved) {
			if (volumetric)
				_volumetricClouds->RenderShadowSlice(a_context, view, 0, kCloudMapSize);
			else
				_cloudProvider->RenderShadowSlice(a_context, view, 0, kCloudMapSize);
		} else {
			const UINT slice = _scheduler.Slice(_cloudTask);
			const UINT first = slice * rowsPerSlice;
			if (first < kCloudMapSize) {
				if (volumetric)
					_volumetricClouds->RenderShadowSlice(a_context, view, first, (std::min)(rowsPerSlice, kCloudMapSize - first));
				else
					_cloudProvider->RenderShadowSlice(a_context, view, first, (std::min)(rowsPerSlice, kCloudMapSize - first));
			}
		}
		_cloudOriginX = originX;
		_cloudOriginY = originY;
		_cloudMapValid = true;
		_cloudMapReady.store(true, std::memory_order_release);
	}

}
