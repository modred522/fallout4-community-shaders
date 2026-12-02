#pragma once

#include <array>
#include <cstdint>

struct ID3D11ShaderResourceView;

namespace cs::render::bright_sources
{
	// The sky's bright sources (the sun, the moon) as they reach the camera, for the camera's glare. The sky's producer
	// (Sky & Atmosphere) publishes them on the render thread before the deferred composite; Post Processing reads them
	// before the imagespace passes of the same frame. Without a producer nothing is published and there is no glare.

	inline constexpr std::uint32_t kMaxSources = 2;

	struct Source
	{
		float direction[3]{ 0.0f, 0.0f, 1.0f };  // unit, world
		float angularRadius = 0.0f;              // the disc's, radians
	};

	struct Frame
	{
		std::uint32_t count = 0;
		std::array<Source, kMaxSources> sources{};
		// StructuredBuffer<float4>, an element per source: rgb the illuminance that reaches the camera past the scene and
		// the clouds (FO4 units: a white surface it lit would have this radiance), a the disc's visible share. Written on
		// the GPU before the frame is published.
		ID3D11ShaderResourceView* illuminance = nullptr;
	};

	// Render thread.
	void Publish(const Frame& a_frame) noexcept;

	// Render thread. This frame's publication (engine::GetFrameCount), or null.
	[[nodiscard]] const Frame* Current() noexcept;
}
