#include "CameraLensModel.h"

#include "Log.h"
#include "Render/EngineCallSite.h"
#include "Render/HookRegistry.h"

#include "RE/A/Actor.h"
#include "RE/C/CameraStates.h"
#include "RE/M/MenuTopicManager.h"
#include "RE/N/NiAVObject.h"
#include "RE/N/NiNode.h"
#include "RE/P/PlayerCamera.h"
#include "RE/T/TESObjectREFR.h"
#include "RE/U/UI.h"
#include "RE/V/VATS.h"

#include <DirectXMath.h>

#include <atomic>
#include <cmath>
#include <numbers>

namespace cs::features::post_processing::camera_lens
{
	namespace
	{
		auto* L = cs::log::Get("cs.feature.postprocessing.camera");

		constexpr float kMinFovDeg = 10.0f;
		constexpr float kMaxFovDeg = 145.0f;
		constexpr float kFovEpsilon = 1e-3f;

		std::atomic_bool g_suppressVanillaLensFlare{ false };
		bool g_vanillaLensFlareHookInstalled = false;

		struct VanillaLensFlare_Hook
		{
			static void thunk(RE::NiCamera* a_camera)
			{
				if (g_suppressVanillaLensFlare.load(std::memory_order_acquire))
					return;
				func(a_camera);
			}
			static inline REL::Relocation<void(RE::NiCamera*)> func;
		};

		[[nodiscard]] bool IsGameplaySuspendMenuOpen() noexcept
		{
			const auto* ui = RE::UI::GetSingleton();
			if (!ui)
				return false;
			return ui->GetMenuOpen("PipboyMenu") ||
			       ui->GetMenuOpen("TerminalMenu") ||
			       ui->GetMenuOpen("WorkshopMenu") ||
			       ui->GetMenuOpen("ContainerMenu") ||
			       ui->GetMenuOpen("BarterMenu") ||
			       ui->GetMenuOpen("LockpickingMenu") ||
			       ui->GetMenuOpen("ScopeMenu") ||
			       ui->GetMenuOpen("ExamineMenu") ||
			       ui->GetMenuOpen("CookingMenu") ||
			       ui->GetMenuOpen("FavoritesMenu") ||
			       ui->GetMenuOpen("PauseMenu") ||
			       ui->GetMenuOpen("MainMenu") ||
			       ui->GetMenuOpen("LoadingMenu");
		}

		[[nodiscard]] bool ProjectWorldPointToUV(
			const engine::WorldCameraRecord& a_camera,
			const RE::NiPoint3& a_worldPos,
			float (&a_outUV)[2],
			float& a_outDistanceMeters) noexcept
		{
			const auto camOrigin = engine::CameraWorldOrigin(a_camera);
			const float dx = a_worldPos.x - camOrigin.x;
			const float dy = a_worldPos.y - camOrigin.y;
			const float dz = a_worldPos.z - camOrigin.z;
			const float distUnits = std::sqrt(dx * dx + dy * dy + dz * dz);
			if (!std::isfinite(distUnits) || distUnits < 1.0f)
				return false;
			a_outDistanceMeters = distUnits * kMetersPerUnit;

			// FO4 row-vector projection: clip = (world - PosAdjust) * ViewProjectionUnjittered.
			const float rx = a_worldPos.x - a_camera.PosAdjust.x;
			const float ry = a_worldPos.y - a_camera.PosAdjust.y;
			const float rz = a_worldPos.z - a_camera.PosAdjust.z;
			const auto& m = a_camera.ViewProjectionUnjittered;
			const float cx = rx * m._11 + ry * m._21 + rz * m._31 + m._41;
			const float cy = rx * m._12 + ry * m._22 + rz * m._32 + m._42;
			const float cw = rx * m._14 + ry * m._24 + rz * m._34 + m._44;
			if (!std::isfinite(cw) || cw <= 1e-4f)
				return false;

			const float ndcX = cx / cw;
			const float ndcY = cy / cw;
			const float u = ndcX * 0.5f + 0.5f;
			const float v = 0.5f - ndcY * 0.5f;
			if (!std::isfinite(u) || !std::isfinite(v) || u < 0.02f || u > 0.98f || v < 0.02f || v > 0.98f)
				return false;
			a_outUV[0] = u;
			a_outUV[1] = v;
			return true;
		}
	}

	void Controller::InstallVanillaLensFlareSuppressionHook()
	{
		if (g_vanillaLensFlareHookInstalled)
			return;
		if (!engine::EnsureDetourInstalled<VanillaLensFlare_Hook>(
				g_vanillaLensFlareHookInstalled,
				RE::ID::BSImagespaceShaderLensFlare::RenderLensFlare,
				"BSImagespaceShaderLensFlare::RenderLensFlare (PostProcessing)")) {
			L->warn("CameraLens: vanilla lens flare suppression hook unavailable.");
		}
	}

	void Controller::SetVanillaLensFlareSuppressed(bool a_suppressed) noexcept
	{
		g_suppressVanillaLensFlare.store(a_suppressed, std::memory_order_release);
	}

	void Controller::UpdateFovOverride(bool a_enableOverride, float a_targetFovDeg) noexcept
	{
		auto* playerCamera = RE::PlayerCamera::GetSingleton();
		if (!playerCamera)
			return;

		if (!a_enableOverride) {
			if (_fovApplied && !_fovExternallyModified && std::abs(playerCamera->worldFOV - _lastAppliedFov) < kFovEpsilon) {
				playerCamera->worldFOV = _restoreFov;
			}
			_fovApplied = false;
			_fovExternallyModified = false;
			return;
		}

		// Never fight iron sights, dialogue, VATS, or Pip-Boy FOV animations.
		if (playerCamera->pipboyMode ||
			(playerCamera->currentState &&
				(playerCamera->currentState->id == RE::CameraStates::kIronSights ||
					playerCamera->currentState->id == RE::CameraStates::kDialogue ||
					playerCamera->currentState->id == RE::CameraStates::kVATS))) {
			return;
		}

		const float target = std::clamp(a_targetFovDeg, kMinFovDeg, kMaxFovDeg);
		if (_fovApplied && std::abs(playerCamera->worldFOV - _lastAppliedFov) >= kFovEpsilon) {
			_fovExternallyModified = true;
		}

		const bool targetChanged = std::abs(target - _lastAppliedFov) >= kFovEpsilon;
		if (_fovApplied && !targetChanged) {
			return;
		}

		if (!_fovApplied || _fovExternallyModified) {
			_restoreFov = playerCamera->worldFOV;
		}
		playerCamera->worldFOV = target;
		_lastAppliedFov = target;
		_fovApplied = true;
		_fovExternallyModified = false;
	}

	void Controller::ResolveDialogueTarget(const engine::WorldCameraRecord* a_camera) noexcept
	{
		_state.dialogueActive = false;
		_state.targetActive = false;
		_state.targetProjected = false;

		if (!a_camera)
			return;

		const auto* playerCamera = RE::PlayerCamera::GetSingleton();
		const auto* topic = RE::MenuTopicManager::GetSingleton();
		const bool inDialogueCamera = playerCamera && playerCamera->currentState &&
		                              playerCamera->currentState->id == RE::CameraStates::kDialogue;
		const bool inDialogueMenu = topic && topic->menuOpen;
		if (!inDialogueCamera && !inDialogueMenu)
			return;

		_state.dialogueActive = true;
		if (!topic)
			return;

		RE::NiPointer<RE::TESObjectREFR> speakerPtr;
		if (topic->speaker)
			speakerPtr = topic->speaker.get();
		if (!speakerPtr && topic->lastSpeaker)
			speakerPtr = topic->lastSpeaker.get();
		auto* ref = speakerPtr.get();
		if (!ref || !ref->Is3DLoaded())
			return;

		RE::NiPoint3 focusPos = ref->GetPosition();
		if (auto* root = ref->Get3D(false)) {
			if (auto* head = root->GetObjectByName("NPC Head [Head]")) {
				focusPos = head->world.translate;
			} else {
				focusPos = root->worldBound.center;
			}
		}

		float uv[2]{ 0.5f, 0.5f };
		float distM = 3.0f;
		const bool projected = ProjectWorldPointToUV(*a_camera, focusPos, uv, distM);
		if (std::isfinite(distM) && distM > 0.1f) {
			_state.targetActive = true;
			_state.targetProjected = projected;
			_state.targetDistanceMeters = distM;
			if (projected) {
				_state.targetScreenUV[0] = uv[0];
				_state.targetScreenUV[1] = uv[1];
			}
		}
	}

	void Controller::UpdateGameplaySuspensions(
		const Settings& a_settings,
		const render::FrameState& a_frameState,
		float a_deltaSec) noexcept
	{
		const auto* playerCamera = RE::PlayerCamera::GetSingleton();
		const auto* vats = RE::VATS::GetSingleton();
		const bool inIronSights = playerCamera && playerCamera->currentState &&
		                          playerCamera->currentState->id == RE::CameraStates::kIronSights;
		const bool inVats = (vats && vats->mode.any(RE::VATS::VATS_MODE_ENUM::kPlayback)) ||
		                    (playerCamera && playerCamera->currentState && playerCamera->currentState->id == RE::CameraStates::kVATS);
		const bool inPipboy = playerCamera && playerCamera->pipboyMode;
		const bool inMenu = a_frameState.mainOrLoading || IsGameplaySuspendMenuOpen();

		const bool suspendDoF = a_frameState.mainOrLoading ||
		                        (a_settings.dofGameplayAutoSuspend && (inIronSights || inVats || inPipboy || inMenu));
		const float targetDoF = suspendDoF ? 0.0f : 1.0f;
		const float dt = std::clamp(a_deltaSec, 0.0f, 0.25f);
		if (a_frameState.HasReset() || dt <= 0.0f) {
			_state.gameplayDoFFade = targetDoF;
		} else {
			// Fast 0.12 s fade-out when entering ADS/menu, gentle 0.20 s return when leaving.
			const float rate = targetDoF < _state.gameplayDoFFade ? 18.0f : 9.0f;
			const float alpha = 1.0f - std::exp(-dt * rate);
			_state.gameplayDoFFade += (targetDoF - _state.gameplayDoFFade) * alpha;
			if (std::abs(_state.gameplayDoFFade - targetDoF) < 1e-3f)
				_state.gameplayDoFFade = targetDoF;
		}

		const bool suspendMotionBlur = a_frameState.mainOrLoading || a_frameState.paused || a_frameState.worldFrozen ||
		                               a_frameState.HasReset() || inPipboy || inMenu;
		_state.gameplayMotionBlurFade = suspendMotionBlur ? 0.0f : 1.0f;
	}

	void Controller::Update(
		const Settings& a_settings,
		const engine::WorldCameraRecord* a_camera,
		const render::FrameState& a_frameState,
		float a_aspectRatio,
		float a_deltaSec) noexcept
	{
		const float aspect = std::clamp(a_aspectRatio, 0.5f, 4.0f);
		const float sensorW = SensorWidthForPreset(a_settings.cameraFilmback, a_settings.cameraSensorWidth);

		_state.sensorWidthMM = sensorW;
		_state.effectiveSensorWidthMM = sensorW;
		_state.aspectRatio = aspect;
		_state.fNumber = std::clamp(a_settings.cameraFNumber, 1.2f, 22.0f);
		_state.apertureBlades = std::clamp(a_settings.cameraApertureBlades, 5u, 9u);
		_state.apertureRoundness = std::clamp(a_settings.cameraApertureRoundness, 0.0f, 1.0f);
		_state.apertureRotationDeg = std::clamp(a_settings.cameraApertureRotation, 0.0f, 360.0f);
		_state.shutterAngleDeg = std::clamp(a_settings.cameraShutterAngle, 0.0f, 360.0f);

		const float overrideFovDeg = ComputeHorizontalFovDeg(sensorW, a_settings.cameraFocalLength);
		UpdateFovOverride(a_settings.cameraFovOverride && !a_frameState.mainOrLoading, overrideFovDeg);

		if (a_camera && a_camera->ProjectionUnjittered._11 > 1e-4f && a_camera->ProjectionUnjittered._22 > 1e-4f) {
			const float p11 = a_camera->ProjectionUnjittered._11;
			const float p22 = a_camera->ProjectionUnjittered._22;
			_state.focalLengthMM = ComputeEquivalentFocalLengthMM(sensorW, p11);
			_state.horizontalFovDeg = 2.0f * std::atan(1.0f / p11) * (180.0f / std::numbers::pi_v<float>);
			_state.verticalFovDeg = 2.0f * std::atan(1.0f / p22) * (180.0f / std::numbers::pi_v<float>);
			_state.valid = true;
		} else {
			_state.focalLengthMM = std::clamp(a_settings.cameraFocalLength, 14.0f, 200.0f);
			_state.horizontalFovDeg = overrideFovDeg;
			_state.verticalFovDeg = 2.0f * std::atan(std::tan(overrideFovDeg * (std::numbers::pi_v<float> / 360.0f)) / aspect) *
			                        (180.0f / std::numbers::pi_v<float>);
			_state.valid = false;
		}

		_state.focusMode = static_cast<FocusMode>(std::min<std::uint32_t>(a_settings.dofFocusMode, 2u));
		_state.manualFocusMeters = std::clamp(a_settings.dofManualFocus, 0.15f, 500.0f);
		_state.focusCoord[0] = std::clamp(a_settings.dofFocusPointX, 0.05f, 0.95f);
		_state.focusCoord[1] = std::clamp(a_settings.dofFocusPointY, 0.05f, 0.95f);
		const float dt = std::clamp(a_deltaSec, 0.0f, 0.25f);
		_state.focusTransitionAlpha = (a_frameState.HasReset() || dt <= 0.0f) ?
		                                  1.0f :
		                                  std::clamp(1.0f - std::exp(-dt * std::clamp(a_settings.dofTransitionSpeed, 0.5f, 30.0f)), 0.02f, 1.0f);

		if (a_settings.dof && a_settings.dofDialogueTargetFocus) {
			ResolveDialogueTarget(a_camera);
		} else {
			_state.dialogueActive = false;
			_state.targetActive = false;
			_state.targetProjected = false;
		}

		UpdateGameplaySuspensions(a_settings, a_frameState, a_deltaSec);

		const float autoDistort = a_settings.lensDistortionAuto ? ComputeAutoDistortionFromFocal(_state.focalLengthMM, sensorW) : 0.0f;
		_state.effectiveDistortion = std::clamp(a_settings.lensDistortion + autoDistort, -0.35f, 0.35f);
		_state.apertureVignetteBoost = a_settings.vignetteFollowAperture ? ComputeApertureVignetteBoost(_state.fNumber) : 0.0f;
		_state.fNumberDiffractionScale = ComputeDiffractionFNumberScale(_state.fNumber);
	}
}
