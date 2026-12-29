#include "Render/BrightSources.h"

#include "Render/Engine.h"

namespace cs::render::bright_sources
{
	namespace
	{
		Frame g_frame;
		std::uint32_t g_publishedFrame = 0;
		bool g_published = false;
	}

	void Publish(const Frame& a_frame) noexcept
	{
		g_frame = a_frame;
		g_publishedFrame = engine::GetFrameCount();
		g_published = true;
	}

	const Frame* Current() noexcept
	{
		if (!g_published || g_publishedFrame != engine::GetFrameCount() || g_frame.count == 0 || !g_frame.illuminance)
			return nullptr;
		return &g_frame;
	}
}
