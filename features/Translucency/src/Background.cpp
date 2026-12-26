#include "Background.h"

#include "Render/ComputePasses.h"
#include "Render/ComputeScope.h"
#include "Render/Engine.h"
#include "Render/RenderExtents.h"
#include "ScreenSpaceReflectionsConstants.h"
#include "Utils/CSUtil.h"

#include <algorithm>

namespace cs::features::translucency
{
	namespace
	{
		constexpr const wchar_t* kPyramidShader = L"Data\\Shaders\\FO4\\ScreenSpaceReflections\\SceneColorPyramidCS.hlsl";
		// The coarsest mip spans 256 pixels: a matte pane a few meters in front of a wall at 4K.
		constexpr std::uint32_t kLevels = 9;
	}

	bool Background::CompileShaders(std::string& a_error)
	{
		const util::ShaderDefines defines{ { "PYRAMID_KEEP_ENERGY", "1" } };
		auto first = util::CompileShaderAs<ID3D11ComputeShader>(kPyramidShader, defines, "CS_ColorMip03");
		auto coarse = util::CompileShaderAs<ID3D11ComputeShader>(kPyramidShader, defines, "CS_ColorMip45");
		if (!first || !coarse) {
			a_error = "Translucency background pyramid failed to compile.";
			return false;
		}
		_firstMips = std::move(first);
		_coarseMips = std::move(coarse);
		return true;
	}

	void Background::Release() noexcept
	{
		_mipViews.clear();
		_mipTargets.clear();
		_texture.reset();
		_width = _height = _levels = _builtLevels = 0;
		_format = DXGI_FORMAT_UNKNOWN;
		_frame = ~0u;
		_valid = false;
	}

	ID3D11ShaderResourceView* Background::Capture(ID3D11DeviceContext* a_context, std::uint32_t a_minLevels)
	{
		if (const auto frame = engine::GetFrameCount(); frame != _frame) {
			_valid = _firstMips && Copy(a_context);
			_frame = frame;
			_builtLevels = _valid ? 1u : 0u;
		}
		if (!_valid)
			return nullptr;
		const std::uint32_t targetLevels = std::clamp(a_minLevels, 1u, _levels);
		if (_builtLevels < targetLevels)
			BuildMips(a_context, targetLevels);
		return _texture->srv.get();
	}

	bool Background::Copy(ID3D11DeviceContext* a_context)
	{
		winrt::com_ptr<ID3D11RenderTargetView> target;
		a_context->OMGetRenderTargets(1, target.put(), nullptr);
		if (!target)
			return false;
		winrt::com_ptr<ID3D11Resource> resource;
		target->GetResource(resource.put());
		const auto source = resource.try_as<ID3D11Texture2D>();
		if (!source)
			return false;
		D3D11_TEXTURE2D_DESC desc{};
		source->GetDesc(&desc);
		D3D11_RENDER_TARGET_VIEW_DESC view{};
		target->GetDesc(&view);
		// The world's color targets; anything else (previews, UNORM menus) shows its background as it is.
		if (desc.SampleDesc.Count != 1 || view.ViewDimension != D3D11_RTV_DIMENSION_TEXTURE2D ||
			(view.Format != DXGI_FORMAT_R11G11B10_FLOAT && view.Format != DXGI_FORMAT_R16G16B16A16_FLOAT))
			return false;

		const auto render = render::GetRenderResolution().render;
		const auto width = (std::min)(render.width ? render.width : desc.Width, desc.Width);
		const auto height = (std::min)(render.height ? render.height : desc.Height, desc.Height);
		if (!_texture || _width != width || _height != height || _format != view.Format) {
			Release();
			const auto levels = render::MipChainLength(width, height, kLevels);
			_texture = render::CreateComputeTexture(width, height, view.Format, "Translucency.Background", levels);
			auto* device = engine::GetDevice();
			for (std::uint32_t i = 0; i < levels; ++i) {
				D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
				srv.Format = view.Format;
				srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
				srv.Texture2D.MostDetailedMip = i;
				srv.Texture2D.MipLevels = 1;
				DX::ThrowIfFailed(device->CreateShaderResourceView(_texture->resource.get(), &srv, _mipViews.emplace_back().put()));
				D3D11_UNORDERED_ACCESS_VIEW_DESC uav{};
				uav.Format = view.Format;
				uav.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
				uav.Texture2D.MipSlice = i;
				DX::ThrowIfFailed(device->CreateUnorderedAccessView(_texture->resource.get(), &uav, _mipTargets.emplace_back().put()));
			}
			_width = width;
			_height = height;
			_format = view.Format;
			_levels = levels;
		}
		const D3D11_BOX box{ 0, 0, 0, width, height, 1 };
		a_context->CopySubresourceRegion(_texture->resource.get(), 0, 0, 0, 0, source.get(), view.Texture2D.MipSlice, &box);
		++_copies;
		return true;
	}

	void Background::BuildMips(ID3D11DeviceContext* a_context, std::uint32_t a_targetLevels)
	{
		if (!_constants) {
			_constants = std::make_unique<buffer::ConstantBuffer>(buffer::ConstantBufferDesc<ssr::Constants>());
			_constants->SetName("Translucency.BackgroundPyramid");
		}
		const auto target = [this](std::uint32_t a_mip) { return a_mip < _levels ? _mipTargets[a_mip].get() : nullptr; };
		// Only the compute stage changes; the draw this runs inside keeps its targets.
		const ComputeScope scope(a_context);
		render::ComputePasses passes(a_context, 0, _constants->CB());
		ssr::Constants constants;
		constants.RenderDim[0] = static_cast<float>(_width);
		constants.RenderDim[1] = static_cast<float>(_height);
		if (_builtLevels < 4u && a_targetLevels > 1u) {
			constants.PassDims[0] = _width;
			constants.PassDims[1] = _height;
			_constants->Update(constants);
			// Mip 0 is the copy itself; the previous-frame outputs of the reflections' first pass stay unbound.
			passes.Run(_firstMips.get(), { _mipViews[0].get(), nullptr }, { nullptr, target(1), target(2), target(3), nullptr, nullptr }, _width, _height, 8, "Translucency background mips 1-3");
			_builtLevels = (std::min)(_levels, 4u);
		}
		while (_builtLevels < a_targetLevels) {
			const std::uint32_t srcMip = _builtLevels - 1u;
			constants.PassDims[0] = (std::max)(_width >> srcMip, 1u);
			constants.PassDims[1] = (std::max)(_height >> srcMip, 1u);
			_constants->Update(constants);
			passes.Run(_coarseMips.get(), { _mipViews[srcMip].get() }, { target(srcMip + 1u), target(srcMip + 2u) }, constants.PassDims[0], constants.PassDims[1], 8, "Translucency background coarse mips");
			_builtLevels = (std::min)(_levels, srcMip + 3u);
		}
	}
}
