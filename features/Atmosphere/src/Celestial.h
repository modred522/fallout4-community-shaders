#pragma once

#include "AtmosphereConstants.h"
#include "AtmosphereSettings.h"
#include "Utils/CSBuffer.h"

#include <DirectXMath.h>
#include <d3d11.h>

#include <array>
#include <cstdint>
#include <memory>
#include <winrt/base.h>

namespace cs::features::atmosphere::celestial
{
	// The sun and moon as the sky draws them (the W0.3 review's item 3d, FO4/Atmosphere/Sky.hlsli Sun and Moon). Where
	// they stand stays the game's and Sky Sync's (the billboards' placement, their fades, the scene light); how they look
	// is the atmosphere's, from the light each casts: the disc's luminance is a multiple of a white surface lit by that
	// light (FO4 units, which carry no 1/pi, so that surface's radiance is the illuminance itself).

	struct Inputs
	{
		DirectX::XMFLOAT3 sunDisc{ 0.0f, 0.0f, 1.0f };  // unit direction to the drawn sun disc (without the twilight lift)
		float sunIlluminance = 0.0f;                    // above the atmosphere, FO4 units
		float moonIlluminance = 0.0f;                   // the game's moonlight above the atmosphere, FO4 units
		DirectX::XMFLOAT3 moonDirection{ 0.0f, 0.0f, -1.0f };
		float moonRadius = 0.0f;  // the moon disc's angular radius, radians; 0 while the moon is not drawn
		// The billboards' fades (the game's and Sky Sync's), which the sky draws them with.
		float sunFade = 0.0f;
		float moonFade = 0.0f;
		bool interior = false;
	};

	// ATMOSPHERE_ROW_SUN_DISC and ATMOSPHERE_ROW_CELESTIAL (FO4/Atmosphere/Rows.hlsli).
	struct Rows
	{
		DirectX::XMFLOAT4 sunDisc{};
		DirectX::XMFLOAT4 celestial{};
	};

	[[nodiscard]] float SunRadius(const Settings& a_settings) noexcept;  // radians

	// The physical disc's luminance over a white surface lit by its light: pi over the disc's solid angle (FO4 units).
	[[nodiscard]] float PhysicalDiscRatio(float a_radius) noexcept;

	[[nodiscard]] Rows MakeRows(const Settings& a_settings, const Inputs& a_inputs) noexcept;

	// The sun's and moon's light that reaches the camera, for the camera's glare: two small compute passes
	// (FO4/Atmosphere/CelestialCS.hlsl), published as the frame's bright sources (Render/BrightSources.h).
	struct Source
	{
		DirectX::XMFLOAT3 direction{ 0.0f, 0.0f, 1.0f };
		float angularRadius = 0.0f;  // radians
		float illuminance = 0.0f;    // above the atmosphere times the billboard's fade (FO4 units); 0 while it does not shine
	};
	inline constexpr std::size_t kSun = 0, kMoon = 1;

	// The sun and the moon while the sky draws them itself; neither shines otherwise.
	[[nodiscard]] std::array<Source, 2> MakeSources(const Settings& a_settings, const Inputs& a_inputs) noexcept;

	struct SourceViews
	{
		ID3D11ShaderResourceView* depth = nullptr;
		// The volumetric clouds' history and mask; both null without traced clouds.
		ID3D11ShaderResourceView* cloudHistory = nullptr;
		ID3D11ShaderResourceView* cloudMask = nullptr;
	};

	class BrightSources
	{
	public:
		// False without the passes; the glare then stays off.
		bool Create(ID3D11Device* a_device);
		// False on a compile failure; the previous shaders stay.
		bool ReloadShaders();
		// The next measurement starts afresh (a cut, a load).
		void Reset() noexcept { _fresh = true; }
		// Render thread, at the post-deferred prepass: the game's 2D cloud layers' opacity toward each source, from Cloud
		// Shadows' cube (a_layerOcclusion: their alpha as the sky draws them, which the volumetric clouds' surface
		// shadows overwrite later in the frame). Without the cube, or on a frame this does not run, no layer hides them.
		void SampleLayers(ID3D11DeviceContext* a_context, const std::array<Source, 2>& a_sources, ID3D11ShaderResourceView* a_layerOcclusion);
		// Render thread, once the clouds and the fog are rendered, with the substrate and the sky consumers' textures bound
		// for compute (Fog.hlsli's slots): measures the sources and publishes them; with none shining, publishes nothing.
		void Update(ID3D11DeviceContext* a_context, const std::array<Source, 2>& a_sources, const SourceViews& a_views, float a_delta);

	private:
		bool CompileShaders();
		CelestialSourceConstants MakeConstants(const std::array<Source, 2>& a_sources, float a_ease, bool a_clouds, bool a_layers) const noexcept;

		winrt::com_ptr<ID3D11ComputeShader> _layersShader, _sourcesShader;
		// An element per source: the 2D layers' opacity (x), and the measured light (rgb) and visible share (a).
		std::unique_ptr<cs::buffer::StructuredBuffer> _layers, _measured;
		cs::buffer::CachedConstantBuffer<CelestialSourceConstants> _constants;
		std::uint32_t _layersFrame = ~0u;  // the frame SampleLayers last wrote
		bool _fresh = true;
	};
}
