#include "UI/NativeBlur.h"

#include "Log.h"
#include "Render/Annotation.h"
#include "Utils/CSUtil.h"

#include <algorithm>
#include <cstring>

namespace cs::ui
{
	namespace
	{
		auto* L = cs::log::Get("cs.ui.blur");
		constexpr const wchar_t* kGlassBlurPath = L"Data\\Shaders\\FO4\\UI\\GlassBlurCS.hlsl";

		DXGI_FORMAT ToTypelessFormat(DXGI_FORMAT a_fmt) noexcept
		{
			switch (a_fmt) {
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
				return a_fmt;
			}
		}

		DXGI_FORMAT ToShaderReadableFormat(DXGI_FORMAT a_fmt) noexcept
		{
			switch (a_fmt) {
			case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
			case DXGI_FORMAT_R8G8B8A8_TYPELESS:
				return DXGI_FORMAT_R8G8B8A8_UNORM;
			case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
			case DXGI_FORMAT_B8G8R8A8_TYPELESS:
				return DXGI_FORMAT_B8G8R8A8_UNORM;
			case DXGI_FORMAT_R10G10B10A2_TYPELESS:
				return DXGI_FORMAT_R10G10B10A2_UNORM;
			default:
				return a_fmt;
			}
		}

		// Save/restore the minimal compute state touched by our 2-pass blur so we never disturb game/upscaler state.
		struct SavedCSState
		{
			ID3D11ComputeShader* cs{};
			ID3D11ShaderResourceView* srv{};
			ID3D11UnorderedAccessView* uav{};
			ID3D11SamplerState* sampler{};
			ID3D11Buffer* cb{};

			void Save(ID3D11DeviceContext* a_ctx) noexcept
			{
				a_ctx->CSGetShader(&cs, nullptr, nullptr);
				a_ctx->CSGetShaderResources(0, 1, &srv);
				a_ctx->CSGetUnorderedAccessViews(0, 1, &uav);
				a_ctx->CSGetSamplers(0, 1, &sampler);
				a_ctx->CSGetConstantBuffers(0, 1, &cb);
			}

			void Restore(ID3D11DeviceContext* a_ctx) noexcept
			{
				ID3D11ShaderResourceView* nullSRV = nullptr;
				ID3D11UnorderedAccessView* nullUAV = nullptr;
				a_ctx->CSSetShaderResources(0, 1, &nullSRV);
				a_ctx->CSSetUnorderedAccessViews(0, 1, &nullUAV, nullptr);

				a_ctx->CSSetShader(cs, nullptr, 0);
				a_ctx->CSSetShaderResources(0, 1, &srv);
				a_ctx->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
				a_ctx->CSSetSamplers(0, 1, &sampler);
				a_ctx->CSSetConstantBuffers(0, 1, &cb);

				if (cs)
					cs->Release();
				if (srv)
					srv->Release();
				if (uav)
					uav->Release();
				if (sampler)
					sampler->Release();
				if (cb)
					cb->Release();
			}
		};
	}

	bool NativeBlur::Initialize(ID3D11Device* a_device) noexcept
	{
		Shutdown();
		if (!a_device)
			return false;

		_downsampleCS = cs::util::CompileShaderAs<ID3D11ComputeShader>(
			"UI/GlassBlurDownsample.CS", kGlassBlurPath, { { "PASS_DOWNSAMPLE", "1" } });
		_blurCS = cs::util::CompileShaderAs<ID3D11ComputeShader>(
			"UI/GlassBlurKawase.CS", kGlassBlurPath, {});
		if (!_downsampleCS || !_blurCS) {
			L->warn("GlassBlurCS compilation failed; falling back to smooth dark glass without live backdrop blur.");
			return false;
		}

		D3D11_BUFFER_DESC cbDesc{};
		cbDesc.ByteWidth = sizeof(BlurCB);
		cbDesc.Usage = D3D11_USAGE_DYNAMIC;
		cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
		cbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
		if (FAILED(a_device->CreateBuffer(&cbDesc, nullptr, _cb.put())))
			return false;

		D3D11_SAMPLER_DESC sampDesc{};
		sampDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
		sampDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
		sampDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
		sampDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
		sampDesc.MaxLOD = D3D11_FLOAT32_MAX;
		if (FAILED(a_device->CreateSamplerState(&sampDesc, _linearClamp.put())))
			return false;

		_ready = true;
		return true;
	}

	void NativeBlur::ReleaseTargets() noexcept
	{
		_sourceCopySRV = nullptr;
		_sourceCopyTex = nullptr;
		_halfAUAV = nullptr;
		_halfASRV = nullptr;
		_halfATex = nullptr;
		_blurUAV = nullptr;
		_blurSRV = nullptr;
		_blurTex = nullptr;
		_width = 0;
		_height = 0;
		_sourceFormat = DXGI_FORMAT_UNKNOWN;
	}

	void NativeBlur::Shutdown() noexcept
	{
		ReleaseTargets();
		_linearClamp = nullptr;
		_cb = nullptr;
		_blurCS = nullptr;
		_downsampleCS = nullptr;
		_ready = false;
	}

	bool NativeBlur::EnsureTargets(
		ID3D11Device* a_device,
		std::uint32_t a_width,
		std::uint32_t a_height,
		DXGI_FORMAT a_format) noexcept
	{
		if (a_width < 8u || a_height < 8u)
			return false;
		if (_sourceCopyTex && _halfATex && _blurTex && _width == a_width && _height == a_height && _sourceFormat == a_format)
			return true;

		ReleaseTargets();

		const DXGI_FORMAT texFmt = ToTypelessFormat(a_format);
		const DXGI_FORMAT srvFmt = ToShaderReadableFormat(a_format);

		D3D11_TEXTURE2D_DESC srcDesc{};
		srcDesc.Width = a_width;
		srcDesc.Height = a_height;
		srcDesc.MipLevels = 1;
		srcDesc.ArraySize = 1;
		srcDesc.Format = texFmt;
		srcDesc.SampleDesc.Count = 1;
		srcDesc.Usage = D3D11_USAGE_DEFAULT;
		srcDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		if (FAILED(a_device->CreateTexture2D(&srcDesc, nullptr, _sourceCopyTex.put()))) {
			L->warn("NativeBlur CreateTexture2D failed ({}x{}, bbFmt={}, texFmt={}).",
				a_width, a_height, static_cast<int>(a_format), static_cast<int>(texFmt));
			return false;
		}

		D3D11_SHADER_RESOURCE_VIEW_DESC srcSrvDesc{};
		srcSrvDesc.Format = srvFmt;
		srcSrvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
		srcSrvDesc.Texture2D.MipLevels = 1;
		if (FAILED(a_device->CreateShaderResourceView(_sourceCopyTex.get(), &srcSrvDesc, _sourceCopySRV.put()))) {
			L->warn("NativeBlur CreateShaderResourceView failed ({}x{}, bbFmt={}, texFmt={}, srvFmt={}).",
				a_width, a_height, static_cast<int>(a_format), static_cast<int>(texFmt), static_cast<int>(srvFmt));
			ReleaseTargets();
			return false;
		}

		const std::uint32_t qW = (std::max)(a_width / 4u, 2u);
		const std::uint32_t qH = (std::max)(a_height / 4u, 2u);

		auto makeQuarter = [&](winrt::com_ptr<ID3D11Texture2D>& a_tex,
							   winrt::com_ptr<ID3D11ShaderResourceView>& a_srv,
							   winrt::com_ptr<ID3D11UnorderedAccessView>& a_uav,
							   const char* a_name) -> bool {
			D3D11_TEXTURE2D_DESC d{};
			d.Width = qW;
			d.Height = qH;
			d.MipLevels = 1;
			d.ArraySize = 1;
			d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
			d.SampleDesc.Count = 1;
			d.Usage = D3D11_USAGE_DEFAULT;
			d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
			if (FAILED(a_device->CreateTexture2D(&d, nullptr, a_tex.put())))
				return false;
			if (FAILED(a_device->CreateShaderResourceView(a_tex.get(), nullptr, a_srv.put())))
				return false;
			if (FAILED(a_device->CreateUnorderedAccessView(a_tex.get(), nullptr, a_uav.put())))
				return false;
			cs::render::annotation::SetName(a_tex.get(), a_name);
			return true;
		};

		if (!makeQuarter(_halfATex, _halfASRV, _halfAUAV, "UI/GlassBlurA") ||
			!makeQuarter(_blurTex, _blurSRV, _blurUAV, "UI/GlassBlurB")) {
			ReleaseTargets();
			return false;
		}

		_width = a_width;
		_height = a_height;
		_sourceFormat = a_format;
		L->info("NativeBlur targets ready ({}x{} -> {}x{}, bbFmt={}, srvFmt={}).",
			a_width, a_height, qW, qH, static_cast<int>(a_format), static_cast<int>(srvFmt));
		return true;
	}

	ID3D11ShaderResourceView* NativeBlur::Update(
		ID3D11Device* a_device,
		ID3D11DeviceContext* a_context,
		ID3D11Texture2D* a_backBuffer) noexcept
	{
		if (!_ready || !a_device || !a_context || !a_backBuffer)
			return nullptr;

		D3D11_TEXTURE2D_DESC bbDesc{};
		a_backBuffer->GetDesc(&bbDesc);
		if (bbDesc.SampleDesc.Count != 1u)
			return nullptr;

		if (!EnsureTargets(a_device, bbDesc.Width, bbDesc.Height, bbDesc.Format))
			return nullptr;

		a_context->CopyResource(_sourceCopyTex.get(), a_backBuffer);

		const std::uint32_t qW = (std::max)(_width / 4u, 2u);
		const std::uint32_t qH = (std::max)(_height / 4u, 2u);

		SavedCSState saved;
		saved.Save(a_context);

		auto dispatch = [&](ID3D11ComputeShader* a_cs,
							ID3D11ShaderResourceView* a_in,
							ID3D11UnorderedAccessView* a_out,
							std::uint32_t a_inW, std::uint32_t a_inH,
							std::uint32_t a_outW, std::uint32_t a_outH,
							float a_offset) {
			D3D11_MAPPED_SUBRESOURCE mapped{};
			if (SUCCEEDED(a_context->Map(_cb.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
				BlurCB cb{};
				cb.invOutputSize[0] = 1.0f / static_cast<float>(a_outW);
				cb.invOutputSize[1] = 1.0f / static_cast<float>(a_outH);
				cb.invInputSize[0] = 1.0f / static_cast<float>(a_inW);
				cb.invInputSize[1] = 1.0f / static_cast<float>(a_inH);
				cb.blurOffset = a_offset;
				std::memcpy(mapped.pData, &cb, sizeof(cb));
				a_context->Unmap(_cb.get(), 0);
			}
			ID3D11ShaderResourceView* nullSRV = nullptr;
			ID3D11UnorderedAccessView* nullUAV = nullptr;
			a_context->CSSetShaderResources(0, 1, &nullSRV);
			a_context->CSSetUnorderedAccessViews(0, 1, &nullUAV, nullptr);

			ID3D11Buffer* cb = _cb.get();
			ID3D11SamplerState* samp = _linearClamp.get();
			a_context->CSSetShader(a_cs, nullptr, 0);
			a_context->CSSetConstantBuffers(0, 1, &cb);
			a_context->CSSetSamplers(0, 1, &samp);
			a_context->CSSetShaderResources(0, 1, &a_in);
			a_context->CSSetUnorderedAccessViews(0, 1, &a_out, nullptr);
			a_context->Dispatch((a_outW + 7u) / 8u, (a_outH + 7u) / 8u, 1u);
		};

		// Pass 1: BackBuffer -> Quarter A (soft Kawase downsample).
		dispatch(_downsampleCS.get(), _sourceCopySRV.get(), _halfAUAV.get(), _width, _height, qW, qH, 1.5f);
		// Then widening tent blurs between the two quarter-size targets, ending in B. The offsets are texels at 4K and
		// scale with the height, so the glass looks alike at every resolution.
		const float unit = static_cast<float>(qH) / 540.0f;
		bool toBlur = true;
		for (const float offset : { 1.6f, 2.8f, 4.6f, 6.6f, 3.6f }) {
			dispatch(_blurCS.get(), toBlur ? _halfASRV.get() : _blurSRV.get(), toBlur ? _blurUAV.get() : _halfAUAV.get(), qW, qH, qW, qH, offset * unit);
			toBlur = !toBlur;
		}

		saved.Restore(a_context);
		return _blurSRV.get();
	}
}
