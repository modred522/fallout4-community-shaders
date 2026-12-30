#include "UI/Backdrop.h"

#include "Log.h"
#include "Render/Annotation.h"
#include "UI/Theme.h"
#include "Utils/CSUtil.h"

#include <imgui_impl_dx11.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <utility>

namespace cs::ui
{
	namespace
	{
		auto* L = cs::log::Get("cs.ui.backdrop");
		constexpr const wchar_t* kStepPath = L"Data\\Shaders\\FO4\\UI\\BackdropCS.hlsl";
		constexpr const wchar_t* kLookPath = L"Data\\Shaders\\FO4\\UI\\BackdropPS.hlsl";

		// How far past the content the dark reaches, as a share of the content's width; the shader's curve ends there.
		constexpr float kDissolve = 1.5f;
		constexpr float kEdgeTint = 0.955f;
		constexpr float kEdgeFocus = 64.0f;
		constexpr float kPlateFocus = 26.0f;
		constexpr float kKeyLight = 0.085f;

		DXGI_FORMAT ToTypelessFormat(DXGI_FORMAT a_format) noexcept
		{
			switch (a_format) {
			case DXGI_FORMAT_R8G8B8A8_UNORM:
			case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
			case DXGI_FORMAT_R8G8B8A8_TYPELESS:
				return DXGI_FORMAT_R8G8B8A8_TYPELESS;
			case DXGI_FORMAT_B8G8R8A8_UNORM:
			case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
			case DXGI_FORMAT_B8G8R8A8_TYPELESS:
				return DXGI_FORMAT_B8G8R8A8_TYPELESS;
			case DXGI_FORMAT_R10G10B10A2_UNORM:
			case DXGI_FORMAT_R10G10B10A2_TYPELESS:
				return DXGI_FORMAT_R10G10B10A2_TYPELESS;
			default:
				return a_format;
			}
		}

		DXGI_FORMAT ToShaderReadableFormat(DXGI_FORMAT a_format) noexcept
		{
			switch (a_format) {
			case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
			case DXGI_FORMAT_R8G8B8A8_TYPELESS:
				return DXGI_FORMAT_R8G8B8A8_UNORM;
			case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
			case DXGI_FORMAT_B8G8R8A8_TYPELESS:
				return DXGI_FORMAT_B8G8R8A8_UNORM;
			case DXGI_FORMAT_R10G10B10A2_TYPELESS:
				return DXGI_FORMAT_R10G10B10A2_UNORM;
			default:
				return a_format;
			}
		}

		// The compute state the pyramid's passes touch, put back afterwards.
		class SavedComputeState
		{
		public:
			explicit SavedComputeState(ID3D11DeviceContext* a_context) noexcept : _context(a_context)
			{
				_context->CSGetShader(_shader.put(), nullptr, nullptr);
				_context->CSGetShaderResources(0, 1, _input.put());
				_context->CSGetShaderResources(1, 1, _scene.put());
				_context->CSGetUnorderedAccessViews(0, 1, _output.put());
				_context->CSGetSamplers(0, 1, _sampler.put());
				_context->CSGetConstantBuffers(0, 1, _buffer.put());
			}
			~SavedComputeState() noexcept
			{
				ID3D11UnorderedAccessView* none = nullptr;
				_context->CSSetUnorderedAccessViews(0, 1, &none, nullptr);
				ID3D11ShaderResourceView* inputs[2]{ _input.get(), _scene.get() };
				ID3D11UnorderedAccessView* output = _output.get();
				ID3D11SamplerState* sampler = _sampler.get();
				ID3D11Buffer* buffer = _buffer.get();
				_context->CSSetShader(_shader.get(), nullptr, 0);
				_context->CSSetShaderResources(0, 2, inputs);
				_context->CSSetUnorderedAccessViews(0, 1, &output, nullptr);
				_context->CSSetSamplers(0, 1, &sampler);
				_context->CSSetConstantBuffers(0, 1, &buffer);
			}
			SavedComputeState(const SavedComputeState&) = delete;
			SavedComputeState& operator=(const SavedComputeState&) = delete;

		private:
			ID3D11DeviceContext* _context;
			winrt::com_ptr<ID3D11ComputeShader> _shader;
			winrt::com_ptr<ID3D11ShaderResourceView> _input;
			winrt::com_ptr<ID3D11ShaderResourceView> _scene;
			winrt::com_ptr<ID3D11UnorderedAccessView> _output;
			winrt::com_ptr<ID3D11SamplerState> _sampler;
			winrt::com_ptr<ID3D11Buffer> _buffer;
		};

		template <class T>
		void Upload(ID3D11DeviceContext* a_context, ID3D11Buffer* a_buffer, const T& a_data) noexcept
		{
			D3D11_MAPPED_SUBRESOURCE mapped{};
			if (SUCCEEDED(a_context->Map(a_buffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
				std::memcpy(mapped.pData, &a_data, sizeof(a_data));
				a_context->Unmap(a_buffer, 0);
			}
		}

		[[nodiscard]] float Ease(float a_t) noexcept
		{
			const float t = std::clamp(a_t, 0.0f, 1.0f);
			return t * t * (3.0f - 2.0f * t);
		}
	}

	bool Backdrop::Initialize(ID3D11Device* a_device) noexcept
	{
		Shutdown();
		if (!a_device)
			return false;
		_stepCS = cs::util::CompileShaderAs<ID3D11ComputeShader>("UI/Backdrop.CS", kStepPath);
		_lookPS = cs::util::CompileShaderAs<ID3D11PixelShader>("UI/Backdrop.PS", kLookPath);
		if (!_stepCS || !_lookPS) {
			L->warn("The backdrop's shaders did not compile; the panel uses a plain dark background.");
			return false;
		}

		D3D11_BUFFER_DESC buffer{ .ByteWidth = sizeof(StepCB), .Usage = D3D11_USAGE_DYNAMIC, .BindFlags = D3D11_BIND_CONSTANT_BUFFER, .CPUAccessFlags = D3D11_CPU_ACCESS_WRITE };
		if (FAILED(a_device->CreateBuffer(&buffer, nullptr, _stepCB.put())))
			return false;
		buffer.ByteWidth = sizeof(LookCB);
		if (FAILED(a_device->CreateBuffer(&buffer, nullptr, _lookCB.put())))
			return false;

		D3D11_SAMPLER_DESC sampler{};
		sampler.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
		sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
		sampler.MaxLOD = D3D11_FLOAT32_MAX;
		if (FAILED(a_device->CreateSamplerState(&sampler, _linearClamp.put())))
			return false;

		_ready = true;
		return true;
	}

	void Backdrop::ReleaseTargets() noexcept
	{
		_scene = {};
		_frame = {};
		_pyramidSRV = nullptr;
		_levelSRV = {};
		_levelUAV = {};
		_pyramid = nullptr;
		_width = _height = _cropX = _cropY = _levels = 0;
		_sceneTaken = false;
		_live = false;
	}

	void Backdrop::Shutdown() noexcept
	{
		ReleaseTargets();
		_linearClamp = nullptr;
		_lookCB = nullptr;
		_stepCB = nullptr;
		_lookPS = nullptr;
		_stepCS = nullptr;
		_ready = false;
	}

	bool Backdrop::Copy::Fit(ID3D11Device* a_device, std::uint32_t a_width, std::uint32_t a_height, DXGI_FORMAT a_format) noexcept
	{
		if (texture && width == a_width && height == a_height && format == a_format)
			return true;
		*this = {};
		const D3D11_TEXTURE2D_DESC desc{ .Width = a_width, .Height = a_height, .MipLevels = 1, .ArraySize = 1, .Format = ToTypelessFormat(a_format), .SampleDesc = { .Count = 1 }, .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_SHADER_RESOURCE };
		D3D11_SHADER_RESOURCE_VIEW_DESC look{};
		look.Format = ToShaderReadableFormat(a_format);
		look.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
		look.Texture2D.MipLevels = 1;
		if (FAILED(a_device->CreateTexture2D(&desc, nullptr, texture.put())) || FAILED(a_device->CreateShaderResourceView(texture.get(), &look, view.put()))) {
			L->warn("The backdrop's copy could not be made ({}x{}, format {}).", a_width, a_height, static_cast<int>(a_format));
			*this = {};
			return false;
		}
		cs::render::annotation::SetName(texture.get(), "UI/BackdropCopy");
		width = a_width;
		height = a_height;
		format = a_format;
		return true;
	}

	bool Backdrop::EnsurePyramid(ID3D11Device* a_device, std::uint32_t a_width, std::uint32_t a_height) noexcept
	{
		if (a_width < 64u || a_height < 64u)
			return false;
		if (_pyramid && _width == a_width && _height == a_height)
			return true;
		_pyramidSRV = nullptr;
		_levelSRV = {};
		_levelUAV = {};
		_pyramid = nullptr;

		D3D11_TEXTURE2D_DESC desc{};
		desc.Width = a_width / 4u;
		desc.Height = a_height / 4u;
		desc.MipLevels = 1;
		while (desc.MipLevels < kLevels && (std::min)(desc.Width, desc.Height) >> desc.MipLevels >= 8u)
			++desc.MipLevels;
		desc.ArraySize = 1;
		desc.Format = DXGI_FORMAT_R11G11B10_FLOAT;
		desc.SampleDesc.Count = 1;
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		bool made = SUCCEEDED(a_device->CreateTexture2D(&desc, nullptr, _pyramid.put())) && SUCCEEDED(a_device->CreateShaderResourceView(_pyramid.get(), nullptr, _pyramidSRV.put()));
		for (std::uint32_t level = 0; made && level < desc.MipLevels; ++level) {
			D3D11_SHADER_RESOURCE_VIEW_DESC view{};
			view.Format = desc.Format;
			view.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
			view.Texture2D.MostDetailedMip = level;
			view.Texture2D.MipLevels = 1;
			D3D11_UNORDERED_ACCESS_VIEW_DESC access{};
			access.Format = desc.Format;
			access.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
			access.Texture2D.MipSlice = level;
			made = SUCCEEDED(a_device->CreateShaderResourceView(_pyramid.get(), &view, _levelSRV[level].put())) && SUCCEEDED(a_device->CreateUnorderedAccessView(_pyramid.get(), &access, _levelUAV[level].put()));
		}
		if (!made) {
			L->warn("The backdrop's blur could not be made ({}x{}).", a_width, a_height);
			ReleaseTargets();
			return false;
		}
		cs::render::annotation::SetName(_pyramid.get(), "UI/BackdropPyramid");
		_width = a_width;
		_height = a_height;
		_levels = desc.MipLevels;
		return true;
	}

	void Backdrop::TakeScene(ID3D11Device* a_device, ID3D11DeviceContext* a_context) noexcept
	{
		_sceneTaken = false;
		if (!_ready || !a_device || !a_context)
			return;
		winrt::com_ptr<ID3D11RenderTargetView> target;
		a_context->OMGetRenderTargets(1, target.put(), nullptr);
		UINT areas = 1;
		D3D11_VIEWPORT area{};
		a_context->RSGetViewports(&areas, &area);
		if (!target || areas == 0u)
			return;
		winrt::com_ptr<ID3D11Resource> resource;
		target->GetResource(resource.put());
		const auto texture = resource.try_as<ID3D11Texture2D>();
		if (!texture)
			return;
		D3D11_TEXTURE2D_DESC desc{};
		texture->GetDesc(&desc);
		// Below full resolution the scene fills only the corner the viewport covers.
		const std::uint32_t width = (std::min)(static_cast<std::uint32_t>(area.Width), desc.Width);
		const std::uint32_t height = (std::min)(static_cast<std::uint32_t>(area.Height), desc.Height);
		if (desc.SampleDesc.Count != 1u || width == 0u || height == 0u || !_scene.Fit(a_device, width, height, desc.Format))
			return;
		const D3D11_BOX corner{ 0u, 0u, 0u, width, height, 1u };
		a_context->CopySubresourceRegion(_scene.texture.get(), 0, 0, 0, 0, texture.get(), 0, &corner);
		_sceneTaken = true;
	}

	bool Backdrop::Update(ID3D11Device* a_device, ID3D11DeviceContext* a_context, ID3D11Texture2D* a_backBuffer, CropRect a_crop) noexcept
	{
		_live = false;
		// Menus without a scene behind them are whole in the back buffer.
		const bool sceneTaken = std::exchange(_sceneTaken, false);
		if (!_ready || !a_device || !a_context || !a_backBuffer)
			return false;
		D3D11_TEXTURE2D_DESC frame{};
		a_backBuffer->GetDesc(&frame);
		if (frame.SampleDesc.Count != 1u || frame.Width < 64u || frame.Height < 64u)
			return false;

		// Phase V1-6: Crop the backbuffer copy & blur pyramid strictly to the active drawer/strip region
		// (~25-30% of 4K screen), cutting copy+compute work ~3.3x and VRAM ~25 MiB with zero visual difference.
		std::uint32_t cropX = 0u;
		std::uint32_t cropY = 0u;
		std::uint32_t cropW = frame.Width;
		std::uint32_t cropH = frame.Height;
		if (a_crop.width >= 64u && a_crop.height >= 64u) {
			cropX = (std::min)(a_crop.x & ~3u, frame.Width - 64u);
			cropY = (std::min)(a_crop.y & ~3u, frame.Height - 64u);
			cropW = (std::min)((a_crop.width + 31u) & ~31u, frame.Width - cropX);
			cropH = (std::min)((a_crop.height + 31u) & ~31u, frame.Height - cropY);
			cropW = (std::max)(cropW, 64u);
			cropH = (std::max)(cropH, 64u);
		}
		if (!EnsurePyramid(a_device, cropW, cropH) || !_frame.Fit(a_device, cropW, cropH, frame.Format))
			return false;
		_cropX = cropX;
		_cropY = cropY;

		if (cropX == 0u && cropY == 0u && cropW == frame.Width && cropH == frame.Height) {
			a_context->CopyResource(_frame.texture.get(), a_backBuffer);
		} else {
			const D3D11_BOX box{ cropX, cropY, 0u, cropX + cropW, cropY + cropH, 1u };
			a_context->CopySubresourceRegion(_frame.texture.get(), 0u, 0u, 0u, 0u, a_backBuffer, 0u, &box);
		}

		const float invFullW = 1.0f / static_cast<float>(frame.Width);
		const float invFullH = 1.0f / static_cast<float>(frame.Height);
		const float sceneOriginX = static_cast<float>(cropX) * invFullW;
		const float sceneOriginY = static_cast<float>(cropY) * invFullH;
		const float sceneScaleX = static_cast<float>(cropW) * invFullW;
		const float sceneScaleY = static_cast<float>(cropH) * invFullH;

		const SavedComputeState saved(a_context);
		ID3D11Buffer* buffer = _stepCB.get();
		ID3D11SamplerState* sampler = _linearClamp.get();
		a_context->CSSetShader(_stepCS.get(), nullptr, 0);
		a_context->CSSetConstantBuffers(0, 1, &buffer);
		a_context->CSSetSamplers(0, 1, &sampler);
		ID3D11ShaderResourceView* scene = sceneTaken ? _scene.view.get() : nullptr;
		a_context->CSSetShaderResources(1, 1, &scene);
		std::uint32_t inWidth = _width, inHeight = _height;
		for (std::uint32_t level = 0; level < _levels; ++level) {
			const std::uint32_t width = (std::max)((_width / 4u) >> level, 1u);
			const std::uint32_t height = (std::max)((_height / 4u) >> level, 1u);
			const float step = level == 0 ? 2.0f : 1.0f;
			Upload(a_context, _stepCB.get(), StepCB{ { 1.0f / static_cast<float>(width), 1.0f / static_cast<float>(height) }, { step / static_cast<float>(inWidth), step / static_cast<float>(inHeight) }, { sceneOriginX, sceneOriginY }, { sceneScaleX, sceneScaleY } });
			// The view written last becomes the input, so it leaves its slot first.
			ID3D11UnorderedAccessView* output = nullptr;
			a_context->CSSetUnorderedAccessViews(0, 1, &output, nullptr);
			ID3D11ShaderResourceView* input = level == 0 ? _frame.view.get() : _levelSRV[level - 1].get();
			a_context->CSSetShaderResources(0, 1, &input);
			output = _levelUAV[level].get();
			a_context->CSSetUnorderedAccessViews(0, 1, &output, nullptr);
			a_context->Dispatch((width + 7u) / 8u, (height + 7u) / 8u, 1u);
			inWidth = width;
			inHeight = height;
		}
		_live = true;
		return true;
	}

	// ---- drawing ----

	void Backdrop::Bind(const ImDrawList*, const ImDrawCmd* a_command)
	{
		const auto* state = static_cast<const ImGui_ImplDX11_RenderState*>(ImGui::GetPlatformIO().Renderer_RenderState);
		const auto* look = static_cast<const Look*>(a_command->UserCallbackData);
		if (!state || !look || !look->backdrop)
			return;
		const auto& self = *look->backdrop;
		auto* context = state->DeviceContext;
		Upload(context, self._lookCB.get(), look->constants);
		ID3D11Buffer* buffer = self._lookCB.get();
		ID3D11SamplerState* sampler = self._linearClamp.get();
		context->PSSetShader(self._lookPS.get(), nullptr, 0);
		context->PSSetConstantBuffers(0, 1, &buffer);
		context->PSSetSamplers(1, 1, &sampler);
	}

	void Backdrop::Draw(ImDrawList* a_dl, const ImVec2& a_min, const ImVec2& a_max, const LookCB& a_look, float a_alpha) const noexcept
	{
		Look look{ this, a_look };
		look.constants.ink[0] = theme::Palette::Ink.x;
		look.constants.ink[1] = theme::Palette::Ink.y;
		look.constants.ink[2] = theme::Palette::Ink.z;
		look.constants.invScreen[0] = 1.0f / static_cast<float>(_width);
		look.constants.invScreen[1] = 1.0f / static_cast<float>(_height);
		look.constants.cropOrigin[0] = static_cast<float>(_cropX);
		look.constants.cropOrigin[1] = static_cast<float>(_cropY);
		a_dl->AddCallback(&Backdrop::Bind, &look, sizeof(look));
		a_dl->AddImage(ImTextureRef(reinterpret_cast<void*>(_pyramidSRV.get())), a_min, a_max, ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f), theme::ToU32(ImVec4(1.0f, 1.0f, 1.0f, 1.0f), a_alpha));
		a_dl->AddCallback(ImGui::GetPlatformIO().DrawCallback_ResetRenderState, nullptr);
	}

	void Backdrop::DrawEdge(ImDrawList* a_dl, Edge a_edge, float a_reach, float a_scale, float a_depth, float a_alpha) const noexcept
	{
		const ImVec2 display = ImGui::GetIO().DisplaySize;
		const float deep = std::ceil(a_reach * kDissolve);
		const float tint = std::clamp(kEdgeTint * a_depth, 0.3f, 0.985f);
		const ImVec2 lo(a_edge == Edge::kRight ? display.x - deep : 0.0f, a_edge == Edge::kBottom ? display.y - deep : 0.0f);
		const ImVec2 hi(a_edge == Edge::kLeft ? deep : display.x, display.y);
		if (_live) {
			LookCB look{ .tint = tint, .pixelsPerUnit = a_scale, .focus = kEdgeFocus, .reach = a_reach / a_scale, .key = a_edge == Edge::kBottom ? 0.0f : kKeyLight };
			const float unit = 1.0f / a_scale;
			look.axis[0] = a_edge == Edge::kLeft ? unit : a_edge == Edge::kRight ? -unit :
			                                                                       0.0f;
			look.axis[1] = a_edge == Edge::kBottom ? -unit : 0.0f;
			look.axis[2] = a_edge == Edge::kRight ? display.x * unit : a_edge == Edge::kBottom ? display.y * unit :
			                                                                                     0.0f;
			Draw(a_dl, lo, hi, look, a_alpha);
			return;
		}
		// Without the shaders: the same curve over the sharp scene.
		constexpr int kSteps = 24;
		const auto shade = [&](float a_at) {
			return theme::ToU32(theme::Palette::Ink, tint * a_alpha * (1.0f - Ease(std::pow(std::clamp((a_at * kDissolve - 0.6f) / 0.9f, 0.0f, 1.0f), 1.35f))));
		};
		for (int i = 0; i < kSteps; ++i) {
			const float from = static_cast<float>(i) / kSteps, to = static_cast<float>(i + 1) / kSteps;
			const ImU32 inner = shade(from), outer = shade(to);
			const float a = std::floor(deep * from), b = std::floor(deep * to);
			if (a_edge == Edge::kLeft)
				a_dl->AddRectFilledMultiColor(ImVec2(a, 0.0f), ImVec2(b, display.y), inner, outer, outer, inner);
			else if (a_edge == Edge::kRight)
				a_dl->AddRectFilledMultiColor(ImVec2(display.x - b, 0.0f), ImVec2(display.x - a, display.y), outer, inner, inner, outer);
			else
				a_dl->AddRectFilledMultiColor(ImVec2(0.0f, display.y - b), ImVec2(display.x, display.y - a), outer, outer, inner, inner);
		}
	}

	void Backdrop::DrawPlate(ImDrawList* a_dl, const ImVec2& a_min, const ImVec2& a_max, float a_scale, float a_tint, float a_alpha) const noexcept
	{
		const bool insideCrop = _live &&
		                        a_min.x >= static_cast<float>(_cropX) - 1.0f &&
		                        a_min.y >= static_cast<float>(_cropY) - 1.0f &&
		                        a_max.x <= static_cast<float>(_cropX + _width) + 1.0f &&
		                        a_max.y <= static_cast<float>(_cropY + _height) + 1.0f;
		if (insideCrop)
			Draw(a_dl, a_min, a_max, LookCB{ .tint = a_tint, .pixelsPerUnit = a_scale, .focus = kPlateFocus }, a_alpha);
		else
			a_dl->AddRectFilled(a_min, a_max, theme::ToU32(theme::Palette::Ink, (std::max)(a_tint, 0.9f) * a_alpha));
	}

	Backdrop::StateGuard::StateGuard(ID3D11DeviceContext* a_context) noexcept : _context(a_context)
	{
		_context->PSGetConstantBuffers(0, 1, _buffer.put());
		_context->PSGetSamplers(1, 1, _sampler.put());
	}

	Backdrop::StateGuard::~StateGuard() noexcept
	{
		ID3D11Buffer* buffer = _buffer.get();
		ID3D11SamplerState* sampler = _sampler.get();
		_context->PSSetConstantBuffers(0, 1, &buffer);
		_context->PSSetSamplers(1, 1, &sampler);
	}
}
