#include "LightGather.h"

#include "Sidecar/LightSidecar.h"

#include <algorithm>
#include <cmath>
#include <mutex>

namespace cs::features::light_limit_fix
{
	namespace
	{
		constexpr auto kInitialised = static_cast<std::uint32_t>(LightFlags::kInitialised);
		constexpr auto kShadowCaster = static_cast<std::uint32_t>(LightFlags::kShadowCaster);
		constexpr auto kNoWater = static_cast<std::uint32_t>(LightFlags::kNoWater);
		constexpr auto kFO4NoVoxelShadow = static_cast<std::uint32_t>(LightFlags::kFO4NoVoxelShadow);
	}

	LightGather::LightGather()
	{
		_lights.reserve(kMaxLights);
		_cones.reserve(kMaxLights);
	}

	void LightGather::Clear()
	{
		_lights.clear();
		_cones.clear();
		_strict.Clear();
		_stats = {};
	}

	void LightGather::Gather(RE::ShadowSceneNode& a_scene, const DirectX::XMFLOAT4& a_posAdjust,
		SidecarSnapshot a_snapshot, LocalShadowResolver a_localShadow)
	{
		Clear();
		const auto add = [&](RE::BSLight* a_light, bool a_shadowList) {
			auto* niLight = a_light ? a_light->GetSourceLight() : nullptr;
			// FO4: TestFrustumCull sets cullResult and fade for both lists.
			if (!niLight || niLight->GetAppCulled() || a_light->cullResult == 255)
				return;

			LightData light = a_snapshot(a_light, true);
			const auto extraFlags = light.lightFlags & kFO4NoVoxelShadow;
			const auto rtLightId = light.pad1;
			if ((light.lightFlags & kInitialised) == 0) {
				light = NativeLightData(*niLight, niLight->GetRadius());
				light.fade *= a_light->currentFade;
				light.lightFlags |= extraFlags;
				light.pad1 = rtLightId;
			}
			const auto& position = niLight->world.translate;
			light.positionWS.data = { position.x - a_posAdjust.x, position.y - a_posAdjust.y, position.z - a_posAdjust.z };

			// FO4: kNegative lights carry negated color; upstream drops them.
			if ((std::abs(light.color.x) + std::abs(light.color.y) + std::abs(light.color.z)) * light.fade <= 1e-4f || light.radius <= 1e-4f)
				return;
			if (_lights.size() >= kMaxLights) {
				++_stats.dropped;
				return;
			}

			if (!a_light->affectWater)
				light.lightFlags |= kNoWater;
			if (a_shadowList) {
				light.lightFlags |= kShadowCaster;
				if (a_localShadow && a_light->IsShadowLight())
					a_localShadow(static_cast<RE::BSShadowLight&>(*a_light), light);
			}
			if (_strict.Mark(*a_light, light))
				++_stats.strictLights;

			ConeData cone;
			if (a_light->GetShape() == RE::BSLight::Shape::kCone) {
				// FO4: native upload adds 0.001 so exponent 0 stays "no cone".
				const auto& direction = niLight->world.rotate[0];
				cone = { .direction = { direction.x, direction.y, direction.z },
					.cosHalfAngle = a_light->cone.cosineCutoff,
					.exponent = a_light->cone.exponent + 0.001f };
				++_stats.coneLights;
			}
			_lights.push_back(light);
			_cones.push_back(cone);
			if (a_shadowList)
				++_stats.shadowLights;
		};

		std::scoped_lock lock(a_scene.lightLock);
		for (auto& light : a_scene.nonShadowLights)
			add(light.get(), false);
		for (auto& light : a_scene.shadowLights)
			add(light.get(), true);
		_stats.lights = static_cast<std::uint32_t>(_lights.size());
	}

	void LightGather::GatherWorld(RE::ShadowSceneNode& a_scene, const DirectX::XMFLOAT4& a_posAdjust,
		float a_maxRangeUnits, std::size_t a_maxCount,
		SidecarSnapshot a_snapshot, LocalShadowResolver a_localShadow)
	{
		Clear();
		const std::size_t limit = std::min(a_maxCount, static_cast<std::size_t>(kMaxLights));
		if (limit == 0 || a_maxRangeUnits <= 1.0f)
			return;

		struct Candidate
		{
			LightData light;
			ConeData cone;
			float sortDist;
		};
		std::vector<Candidate> candidates;
		candidates.reserve(std::min<std::size_t>(limit, 256u));

		const float fadeStart = a_maxRangeUnits * 0.80f;
		const float invFadeSpan = 1.0f / std::max(a_maxRangeUnits - fadeStart, 1.0f);

		const auto add = [&](RE::BSLight* a_light, bool a_shadowList) {
			auto* niLight = a_light ? a_light->GetSourceLight() : nullptr;
			// Intentionally ignore a_light->cullResult (camera frustum cull) and render currentFade so rotating
			// the camera never drops off-screen room lights out of world-space GI surface relighting.
			if (!niLight || niLight->GetAppCulled())
				return;

			LightData light = a_snapshot(a_light, false);
			const auto extraFlags = light.lightFlags & kFO4NoVoxelShadow;
			const auto rtLightId = light.pad1;
			if ((light.lightFlags & kInitialised) == 0) {
				light = NativeLightData(*niLight, niLight->GetRadius());
				light.lightFlags |= extraFlags;
				light.pad1 = rtLightId;
			}

			const auto& position = niLight->world.translate;
			const float rx = position.x - a_posAdjust.x;
			const float ry = position.y - a_posAdjust.y;
			const float rz = position.z - a_posAdjust.z;
			const float dist = std::sqrt(rx * rx + ry * ry + rz * rz);
			const float signedDist = dist - light.radius;
			if (signedDist > a_maxRangeUnits || light.radius <= 1e-4f)
				return;

			// Smooth radial fade at outer GI bubble edge so lights never pop on camera translation.
			if (signedDist > fadeStart) {
				const float t = std::clamp((signedDist - fadeStart) * invFadeSpan, 0.0f, 1.0f);
				light.fade *= 1.0f - t * t * (3.0f - 2.0f * t);
			}
			if ((std::abs(light.color.x) + std::abs(light.color.y) + std::abs(light.color.z)) * light.fade <= 1e-4f)
				return;

			light.positionWS.data = { rx, ry, rz };
			if (!a_light->affectWater)
				light.lightFlags |= kNoWater;
			if (a_shadowList) {
				light.lightFlags |= kShadowCaster;
				if (a_localShadow && a_light->IsShadowLight())
					a_localShadow(static_cast<RE::BSShadowLight&>(*a_light), light);
			}

			ConeData cone{};
			if (a_light->GetShape() == RE::BSLight::Shape::kCone) {
				const auto& direction = niLight->world.rotate[0];
				cone = { .direction = { direction.x, direction.y, direction.z },
					.cosHalfAngle = a_light->cone.cosineCutoff,
					.exponent = a_light->cone.exponent + 0.001f };
			}
			candidates.push_back({ light, cone, signedDist });
		};

		{
			std::scoped_lock lock(a_scene.lightLock);
			for (auto& light : a_scene.nonShadowLights)
				add(light.get(), false);
			for (auto& light : a_scene.shadowLights)
				add(light.get(), true);
		}

		if (candidates.size() > limit) {
			std::nth_element(candidates.begin(), candidates.begin() + static_cast<std::ptrdiff_t>(limit), candidates.end(),
				[](const Candidate& a, const Candidate& b) noexcept { return a.sortDist < b.sortDist; });
			candidates.resize(limit);
		}

		for (const auto& c : candidates) {
			_lights.push_back(c.light);
			_cones.push_back(c.cone);
		}
		_stats.lights = static_cast<std::uint32_t>(_lights.size());
	}
}
