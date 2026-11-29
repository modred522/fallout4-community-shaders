#pragma once

#include <d3d11.h>

#include <cstdint>
#include <string_view>

namespace cs::features::atmosphere
{
	// The cloud shadow map a provider writes: top-down, anchored in absolute world XY, the transmittance of the sun's
	// ray from a ground point through the clouds (R16 float).
	struct CloudMapView
	{
		ID3D11UnorderedAccessView* uav = nullptr;
		UINT size = 0;
		float originX = 0.0f, originY = 0.0f;  // absolute world units, the map's center
		float extent = 0.0f;                   // world units across
		float cameraX = 0.0f, cameraY = 0.0f;  // absolute world units
		float sunX = 0.0f, sunY = 0.0f, sunZ = 1.0f;
	};

	// A cloud source for Sky & Atmosphere. It writes the cloud shadow map in row slices, so a heavy provider spreads
	// its cost over ShadowSlices() frames; the fog, the froxel volume and the aerial perspective read the map. A provider
	// that draws its own clouds (a volumetric renderer) also composites them over the sky after the sky draws. The game's
	// 2D cloud layers are the first provider.
	class CloudProvider
	{
	public:
		virtual ~CloudProvider() = default;
		virtual std::string_view Name() const = 0;
		// Whether the provider can write the map this frame.
		virtual bool Available() const = 0;
		virtual std::uint32_t ShadowSlices() const { return 4; }
		// Writes rows [a_firstRow, a_firstRow + a_rows) of the map. The compute state is the caller's to restore.
		virtual void RenderShadowSlice(ID3D11DeviceContext* a_context, const CloudMapView& a_view, UINT a_firstRow, UINT a_rows) = 0;
		virtual bool RendersSky() const { return false; }
		// After the sky draws, before water and transparency (PostForwardSky).
		virtual void RenderSky(ID3D11DeviceContext*) {}
	};
}
