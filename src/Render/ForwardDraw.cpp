#include "Render/ForwardDraw.h"

#include "Feature.h"
#include "PCH.h"
#include "Render/Engine.h"
#include "Render/RenderHooks.h"
#include "Render/RuntimeCallback.h"
#include "Render/ShaderInjection.h"
#include "Render/ShaderObservers.h"
#include "Render/SkyReflectionCube.h"
#include "Render/SubstrateSlots.h"
#include "Utils/CSBuffer.h"
#include "World/Sky.h"

#include "RE/B/BSGeometry.h"
#include "RE/B/BSRenderPass.h"
#include "RE/B/BSShaderAccumulator.h"
#include "RE/B/BSShaderManager.h"

#include <vector>

namespace cs::render::forward_draw
{
	namespace
	{
		struct Subscription
		{
			Feature* owner;
			std::string_view label;
			Observer observer;
		};

		std::vector<Subscription> g_subscriptions;
		thread_local Draw t_draw;
		thread_local bool t_active = false;
		// The sky draw's own flags (kInReflection, kIsSun, kIsMoon).
		thread_local std::uint32_t t_skyFlags = 0;

		buffer::CachedConstantBuffer<ForwardDrawCB> g_buffer;

		void SetupGeometry(RE::BSShader*, RE::BSRenderPass* a_pass) noexcept
		{
			auto* accumulator = RE::BSShaderManager::GetCurrentAccumulator();
			const auto* geometry = a_pass ? a_pass->geometry : nullptr;
			t_draw = { a_pass, engine::IsWorldAccumulator(accumulator), geometry ? geometry->worldBound.fRadius : 0.0f };
			t_active = true;
			for (const auto& subscription : g_subscriptions)
				RunRenderCallback(subscription.owner, subscription.label, [&] { subscription.observer(t_draw); });
		}

		// Sky draws carry what they show; the effect and water subscribers do not see them.
		void SetupSkyGeometry(RE::BSShader*, RE::BSRenderPass* a_pass) noexcept
		{
			const auto* geometry = a_pass ? a_pass->geometry : nullptr;
			t_draw = { a_pass, false, geometry ? geometry->worldBound.fRadius : 0.0f };
			std::uint32_t flags = 0;
			RunRenderCallback(nullptr, "forward draw sky object", [&] {
				switch (engine::ClassifySkyGeometry(geometry)) {
				case engine::SkyObject::kSun:
					flags |= kIsSun;
					break;
				case engine::SkyObject::kMoon:
					flags |= kIsMoon;
					break;
				default:
					break;
				}
				if (engine::GetSkyReflectionCubeCapture() || engine::IsInWaterUpdate())
					flags |= kInReflection;
			});
			t_skyFlags = flags;
			t_active = true;
		}

		void RestoreGeometry(RE::BSShader*, RE::BSRenderPass*) noexcept
		{
			t_active = false;
			t_draw = {};
			t_skyFlags = 0;
		}
	}

	void Subscribe(Feature* a_owner, std::string_view a_label, Observer a_observer)
	{
		g_subscriptions.push_back({ a_owner, a_label, a_observer });
	}

	const Draw* Current() noexcept
	{
		return t_active ? &t_draw : nullptr;
	}

	void Install()
	{
		for (const auto target : kTargets) {
			const bool sky = target == engine::ShaderInjectionTarget::kBsSky;
			engine::ObserveShaderGeometry(target, { sky ? &SetupSkyGeometry : &SetupGeometry, &RestoreGeometry });
		}
	}

	void Initialize(ID3D11Device* a_device)
	{
		if (!a_device)
			return;
		g_buffer.Create("Render/ForwardDraw.Descriptor");
	}

	void BindDescriptor(ID3D11DeviceContext* a_context) noexcept
	{
		ID3D11Buffer* bound = nullptr;
		RunRenderCallback(nullptr, "forward draw descriptor", [&] {
			ForwardDrawCB next;
			if (t_active) {
				if (t_draw.inWorld)
					next.ExtraShaderDescriptor |= kInWorld;
				next.ExtraShaderDescriptor |= t_skyFlags;
				next.EffectRadius = t_draw.effectRadius;
			}
			bound = g_buffer.Update(next);
		});
		engine::BindInjectionConstantBuffers(a_context, kForwardDrawSlot, 1, &bound);
	}
}
