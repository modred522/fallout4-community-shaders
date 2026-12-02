#include "Celestial.h"

#include "Log.h"
#include "Render/Annotation.h"
#include "Render/BrightSources.h"
#include "Render/ComputeScope.h"
#include "Render/Engine.h"
#include "Render/RendererContext.h"
#include "Render/SharedData.h"
#include "Render/SubstrateSlots.h"
#include "Utils/CSUtil.h"

#include <algorithm>
#include <cmath>
#include <exception>

namespace cs::features::atmosphere::celestial
{
	namespace
	{
		auto* L = cs::log::Get("cs.feature.atmosphere");

		constexpr float kPi = 3.14159265f;
		constexpr auto kSourcesPath = L"Data\\Shaders\\FO4\\Atmosphere\\CelestialCS.hlsl";
		// The measurement eases over a few frames: the disc's 64 points move with the anti-aliasing's jitter.
		constexpr float kEaseSeconds = 0.05f;
		// CelestialCS.hlsl's resources.
		constexpr UINT kLayerCubeSlot = 3, kLayersUAVSlot = 1;
		constexpr UINT kDepthSlot = 0, kHistorySlot = 1, kLayersSlot = 2, kSourcesUAVSlot = 0;

		winrt::com_ptr<ID3D11ComputeShader> CompileCompute(std::string_view a_name, const char* a_entry)
		{
			const cs::util::ShaderDefines substrate{ { "FO4CS_SUBSTRATE", "1" } };
			auto shader = cs::util::CompileShaderAs<ID3D11ComputeShader>(kSourcesPath, substrate, a_entry);
			if (shader)
				cs::util::detail::SetShaderName(shader.get(), a_name);
			else
				L->error("Sky & Atmosphere: {} did not compile; the sun and moon cast no glare", a_name);
			return shader;
		}

		std::unique_ptr<cs::buffer::StructuredBuffer> CreateSourceBuffer(std::string_view a_name)
		{
			auto buffer = std::make_unique<cs::buffer::StructuredBuffer>(cs::buffer::StructuredBufferDesc<DirectX::XMFLOAT4>(2), 2);
			buffer->CreateSRV();
			buffer->CreateUAV();
			buffer->SetName(a_name);
			return buffer;
		}
	}

	float SunRadius(const Settings& a_settings) noexcept
	{
		return std::clamp(a_settings.sunDiameter, 0.1f, 5.0f) * 0.5f * kPi / 180.0f;
	}

	float PhysicalDiscRatio(float a_radius) noexcept
	{
		// The solid angle 2 pi (1 - cos r), with 1 - cos r as 2 sin^2(r / 2) to keep its precision at small radii.
		const float half = std::sin(a_radius * 0.5f);
		const float solidAngle = 4.0f * kPi * half * half;
		return solidAngle > 0.0f ? kPi / solidAngle : 0.0f;
	}

	Rows MakeRows(const Settings& a_settings, const Inputs& a_inputs) noexcept
	{
		const float radius = SunRadius(a_settings);
		const bool drawn = a_settings.fixCelestialBodies && !a_inputs.interior;
		// Never above the physical ratio, past which the disc would carry more light than the sunlight it stands for.
		const float sunRatio = (std::min)(a_settings.sunDiscBrightness, PhysicalDiscRatio(radius));
		Rows rows;
		rows.sunDisc = { a_inputs.sunDisc.x, a_inputs.sunDisc.y, a_inputs.sunDisc.z, radius };
		rows.celestial = { drawn ? sunRatio * a_inputs.sunIlluminance : 0.0f, drawn ? a_settings.moonDiscBrightness * a_inputs.moonIlluminance : 0.0f,
			drawn ? 1.0f : 0.0f, 0.0f };
		return rows;
	}

	std::array<Source, 2> MakeSources(const Settings& a_settings, const Inputs& a_inputs) noexcept
	{
		std::array<Source, 2> sources{};
		// The weather's billboards keep their painted glow and lens flare; the glare is the drawn discs' only.
		if (!a_settings.fixCelestialBodies || a_inputs.interior)
			return sources;
		// The glare stands for the light itself, not the disc's capped luminance (MakeRows).
		sources[kSun] = { a_inputs.sunDisc, SunRadius(a_settings), (std::max)(a_inputs.sunIlluminance * a_inputs.sunFade, 0.0f) };
		if (a_inputs.moonRadius > 0.0f)
			sources[kMoon] = { a_inputs.moonDirection, a_inputs.moonRadius, (std::max)(a_inputs.moonIlluminance * a_inputs.moonFade, 0.0f) };
		return sources;
	}

	bool BrightSources::CompileShaders()
	{
		auto layers = CompileCompute("Atmosphere/CelestialLayers.CS", "CS_CelestialLayers");
		auto sources = CompileCompute("Atmosphere/CelestialSources.CS", "CS_CelestialSources");
		if (!layers || !sources)
			return false;
		_layersShader = std::move(layers);
		_sourcesShader = std::move(sources);
		return true;
	}

	bool BrightSources::Create(ID3D11Device* a_device)
	{
		if (!a_device || !CompileShaders())
			return false;
		try {
			_layers = CreateSourceBuffer("Atmosphere/CelestialLayers");
			_measured = CreateSourceBuffer("Atmosphere/BrightSources");
			_constants.Create("Atmosphere/CelestialSources.Buffer");
		} catch (const std::exception& e) {
			L->error("Sky & Atmosphere: the bright sources' buffers failed ({}); the sun and moon cast no glare", e.what());
			_layers.reset();
			_measured.reset();
			return false;
		}
		_fresh = true;
		return true;
	}

	bool BrightSources::ReloadShaders()
	{
		return CompileShaders();
	}

	CelestialSourceConstants BrightSources::MakeConstants(const std::array<Source, 2>& a_sources, float a_ease, bool a_clouds, bool a_layers) const noexcept
	{
		CelestialSourceConstants constants{};
		for (std::size_t i = 0; i < a_sources.size(); ++i) {
			const auto& source = a_sources[i];
			constants.source[i] = { source.direction.x, source.direction.y, source.direction.z, source.angularRadius };
			constants.sourceLight[i] = { source.illuminance, source.illuminance > 0.0f ? 1.0f : 0.0f, 0.0f, 0.0f };
		}
		constants.options = { a_ease, a_clouds ? 1.0f : 0.0f, a_layers ? 1.0f : 0.0f, 0.0f };
		return constants;
	}

	namespace
	{
		bool AnyShines(const std::array<Source, 2>& a_sources) noexcept
		{
			return std::ranges::any_of(a_sources, [](const Source& a_source) { return a_source.illuminance > 0.0f && a_source.angularRadius > 0.0f; });
		}
	}

	void BrightSources::SampleLayers(ID3D11DeviceContext* a_context, const std::array<Source, 2>& a_sources, ID3D11ShaderResourceView* a_layerOcclusion)
	{
		if (!a_context || !_layersShader || !_layers || !AnyShines(a_sources))
			return;
		ID3D11Buffer* constants = _constants.Update(MakeConstants(a_sources, 1.0f, false, a_layerOcclusion != nullptr));
		if (!constants)
			return;
		cs::render::annotation::ScopedEvent event("Atmosphere::CelestialLayers");
		cs::ComputeScope scope(a_context, kLayerCubeSlot + 1, 0, kLayersUAVSlot + 1, 1);
		a_context->CSSetConstantBuffers(0, 1, &constants);
		a_context->CSSetShaderResources(kLayerCubeSlot, 1, &a_layerOcclusion);
		ID3D11SamplerState* sampler = cs::render::GetLinearClampSampler();
		a_context->CSSetSamplers(cs::render::kLinearClampSamplerSlot.first, 1, &sampler);
		ID3D11UnorderedAccessView* uav = _layers->UAV();
		a_context->CSSetUnorderedAccessViews(kLayersUAVSlot, 1, &uav, nullptr);
		a_context->CSSetShader(_layersShader.get(), nullptr, 0);
		a_context->Dispatch(1, 1, 1);
		ID3D11SamplerState* noSampler = nullptr;
		a_context->CSSetSamplers(cs::render::kLinearClampSamplerSlot.first, 1, &noSampler);
		_layersFrame = cs::engine::GetFrameCount();
	}

	void BrightSources::Update(ID3D11DeviceContext* a_context, const std::array<Source, 2>& a_sources, const SourceViews& a_views, float a_delta)
	{
		if (!a_context || !_sourcesShader || !_measured || !a_views.depth || !AnyShines(a_sources)) {
			// The next source to shine starts from its own measurement, not from the last one's.
			_fresh = true;
			return;
		}
		const bool clouds = a_views.cloudHistory && a_views.cloudMask;
		const float ease = _fresh ? 1.0f : 1.0f - std::exp(-(std::max)(a_delta, 0.0f) / kEaseSeconds);
		ID3D11Buffer* constants = _constants.Update(MakeConstants(a_sources, ease, clouds, false));
		if (!constants)
			return;
		{
			cs::render::annotation::ScopedEvent event("Atmosphere::BrightSources");
			// The main depth target leaves the output merger while the pass reads it.
			cs::engine::ComputeOMScope scope(a_context, kLayersSlot + 1, 0, kSourcesUAVSlot + 1, 1);
			a_context->CSSetConstantBuffers(0, 1, &constants);
			// The 2D layers' share only from this frame's SampleLayers; unbound, none.
			ID3D11ShaderResourceView* srvs[3]{ a_views.depth, clouds ? a_views.cloudHistory : nullptr,
				_layersFrame == cs::engine::GetFrameCount() ? _layers->SRV() : nullptr };
			a_context->CSSetShaderResources(kDepthSlot, 3, srvs);
			ID3D11UnorderedAccessView* uav = _measured->UAV();
			a_context->CSSetUnorderedAccessViews(kSourcesUAVSlot, 1, &uav, nullptr);
			a_context->CSSetShader(_sourcesShader.get(), nullptr, 0);
			// A group per source.
			a_context->Dispatch(static_cast<UINT>(a_sources.size()), 1, 1);
		}
		_fresh = false;

		cs::render::bright_sources::Frame frame;
		frame.count = static_cast<std::uint32_t>(a_sources.size());
		for (std::size_t i = 0; i < a_sources.size(); ++i) {
			const auto& source = a_sources[i];
			frame.sources[i] = { { source.direction.x, source.direction.y, source.direction.z }, source.angularRadius };
		}
		frame.illuminance = _measured->SRV();
		cs::render::bright_sources::Publish(frame);
	}
}
