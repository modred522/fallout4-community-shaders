#pragma once

#include "Utils/CSBuffer.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include <d3d11.h>
#include <winrt/base.h>

namespace cs::features::ssr
{
	struct Constants;
}

namespace cs::features::translucency
{
	// The picture before the frame's first glass, render-sized, with a blurred mip chain: what rough and solid bodies show
	// behind them, and what every glass reflects. The mips are Screen Space Reflections' color pyramid
	// (SceneColorPyramidCS.hlsl), built from this frame's color.
	class Background
	{
	public:
		[[nodiscard]] bool CompileShaders(std::string& a_error);
		// Render thread, inside a draw. Copies the bound color target once per frame and builds mips lazily up to a_minLevels.
		[[nodiscard]] ID3D11ShaderResourceView* Capture(ID3D11DeviceContext* a_context, std::uint32_t a_minLevels = 9u);
		[[nodiscard]] std::uint32_t Levels() const noexcept { return _builtLevels; }
		[[nodiscard]] std::uint64_t Copies() const noexcept { return _copies; }
		void Release() noexcept;

	private:
		[[nodiscard]] bool Copy(ID3D11DeviceContext* a_context);
		void BuildMips(ID3D11DeviceContext* a_context, std::uint32_t a_targetLevels);

		winrt::com_ptr<ID3D11ComputeShader> _firstMips;
		winrt::com_ptr<ID3D11ComputeShader> _coarseMips;
		std::unique_ptr<buffer::ConstantBuffer> _constants;
		std::unique_ptr<buffer::Texture2D> _texture;
		std::vector<winrt::com_ptr<ID3D11ShaderResourceView>> _mipViews;
		std::vector<winrt::com_ptr<ID3D11UnorderedAccessView>> _mipTargets;
		std::uint32_t _width = 0;
		std::uint32_t _height = 0;
		std::uint32_t _levels = 0;
		std::uint32_t _builtLevels = 0;
		DXGI_FORMAT _format = DXGI_FORMAT_UNKNOWN;
		std::uint32_t _frame = ~0u;
		bool _valid = false;
		std::uint64_t _copies = 0;
	};
}
