#pragma once

#include <cstdint>
#include <d3d11.h>
#include <winrt/base.h>

namespace cs::ui
{
	// Lightweight 2-pass quarter-res Dual-Kawase backdrop blur for frosted-glass panels.
	// Runs strictly when the native UI is visible (0.000 ms when closed).
	class NativeBlur
	{
	public:
		bool Initialize(ID3D11Device* a_device) noexcept;
		void Shutdown() noexcept;
		void ReleaseTargets() noexcept;

		// Captures backbuffer and updates the blurred quarter-res SRV; returns null on failure.
		[[nodiscard]] ID3D11ShaderResourceView* Update(
			ID3D11Device* a_device,
			ID3D11DeviceContext* a_context,
			ID3D11Texture2D* a_backBuffer) noexcept;

		[[nodiscard]] ID3D11ShaderResourceView* BlurSRV() const noexcept { return _blurSRV.get(); }

	private:
		struct alignas(16) BlurCB
		{
			float invOutputSize[2];
			float invInputSize[2];
			float blurOffset;
			float pad[3];
		};

		bool EnsureTargets(ID3D11Device* a_device, std::uint32_t a_width, std::uint32_t a_height, DXGI_FORMAT a_format) noexcept;

		winrt::com_ptr<ID3D11ComputeShader> _downsampleCS;
		winrt::com_ptr<ID3D11ComputeShader> _blurCS;
		winrt::com_ptr<ID3D11Buffer> _cb;
		winrt::com_ptr<ID3D11SamplerState> _linearClamp;

		winrt::com_ptr<ID3D11Texture2D> _sourceCopyTex;
		winrt::com_ptr<ID3D11ShaderResourceView> _sourceCopySRV;

		winrt::com_ptr<ID3D11Texture2D> _halfATex;
		winrt::com_ptr<ID3D11ShaderResourceView> _halfASRV;
		winrt::com_ptr<ID3D11UnorderedAccessView> _halfAUAV;

		winrt::com_ptr<ID3D11Texture2D> _blurTex;
		winrt::com_ptr<ID3D11ShaderResourceView> _blurSRV;
		winrt::com_ptr<ID3D11UnorderedAccessView> _blurUAV;

		std::uint32_t _width{};
		std::uint32_t _height{};
		DXGI_FORMAT _sourceFormat{ DXGI_FORMAT_UNKNOWN };
		bool _ready{};
	};
}
