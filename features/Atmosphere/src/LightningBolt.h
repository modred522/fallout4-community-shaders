#pragma once

#include "AtmosphereConstants.h"
#include "LightningGeometry.h"
#include "Render/ScopedContextState.h"
#include "Utils/CSBuffer.h"

#include <d3d11_1.h>

#include <cstdint>
#include <memory>
#include <vector>
#include <winrt/base.h>

namespace cs::features::atmosphere
{
	struct LightningBoltInputs
	{
		std::uint32_t strikeId = 0;
		std::uint32_t seed = 0;
		cs::weather::lightning::BoltKind kind = cs::weather::lightning::BoltKind::kSheet;
		float anchorRelKm[3]{};
		float cloudBaseRelKm = 1.4f;
		float groundZRelKm = -0.25f;
		float baseLightRgb[3]{};  // FO4 HDR units, climate TOA sun anchored * LightningIntensity * physicalShare
		float trunkPulse = 0.0f;
		float branchPulse = 0.0f;
		float leaderProgress = 1.0f;
		float returnWave = 1.0f;
		float dartProgress = 1.0f;
		float elapsedSec = 0.0f;
	};

	struct LightningBoltViews
	{
		ID3D11ShaderResourceView* sceneDepth = nullptr;
		ID3D11ShaderResourceView* cloudHistory = nullptr;
		ID3D11ShaderResourceView* cloudMask = nullptr;
		// Atmosphere fog & aerial LUT views (bound at t92..t97, t104..t105 via Atmosphere::BindConsumers).
		ID3D11ShaderResourceView* transmittance = nullptr;
		ID3D11ShaderResourceView* skyView = nullptr;
		ID3D11ShaderResourceView* aerial = nullptr;
		ID3D11ShaderResourceView* ambient = nullptr;
		ID3D11ShaderResourceView* froxel = nullptr;
		ID3D11ShaderResourceView* skyFog = nullptr;
		ID3D11ShaderResourceView* farFog = nullptr;
		ID3D11ShaderResourceView* skyShadow = nullptr;
	};

	// Renders 3D procedural branching lightning channels in PostForwardSky right after VolumetricClouds::Composite.
	// Lazily allocates GPU buffers only on the first active CG/IC strike when CloudLightningBolts is enabled (0 VRAM / 0 GPU idle).
	class LightningBoltRenderer
	{
	public:
		bool Create(ID3D11Device* a_device);
		bool ReloadShaders();
		void Render(ID3D11DeviceContext* a_context, const LightningBoltInputs& a_inputs, const LightningBoltViews& a_views);
		void Invalidate() noexcept { _cachedStrikeId = 0; _cachedSegmentCount = 0; }

	private:
		bool CompileShaders();
		bool EnsureDynamicResources(ID3D11Device* a_device);

		winrt::com_ptr<ID3D11Device> _device;
		winrt::com_ptr<ID3DDeviceContextState> _contextState;
		winrt::com_ptr<ID3D11VertexShader> _vs;
		winrt::com_ptr<ID3D11PixelShader> _ps;
		winrt::com_ptr<ID3D11BlendState> _additiveBlend;
		winrt::com_ptr<ID3D11RasterizerState> _rasterizer;
		winrt::com_ptr<ID3D11DepthStencilState> _depthDisabled;
		std::unique_ptr<buffer::ConstantBuffer> _cb;

		winrt::com_ptr<ID3D11Buffer> _segmentBuffer;
		winrt::com_ptr<ID3D11ShaderResourceView> _segmentSRV;

		std::uint32_t _cachedStrikeId = 0;
		UINT _cachedSegmentCount = 0;
		std::vector<LightningBoltSegment> _segments;
	};
}
