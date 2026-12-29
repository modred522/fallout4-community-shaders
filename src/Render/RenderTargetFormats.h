#pragma once

#include <cstdint>
#include <dxgiformat.h>

namespace RE::BSGraphics
{
	enum class RenderTargetID : std::int32_t;
}

namespace cs::engine
{
	// Call during Load, before the renderer creates targets; false on conflict.
	[[nodiscard]] bool RequestRenderTargetFormat(RE::BSGraphics::RenderTargetID a_target, DXGI_FORMAT a_format);
	// Enables selective SHARED_NTHANDLE injection on FO4's 4 Color G-Buffer MRTs for zero-copy D3D12 reading
	// (never touches kMain DSV or IMMUTABLE DDS textures; retries unmodified on any driver rejection).
	void RequestSharedGBufferColorTargets() noexcept;
}
