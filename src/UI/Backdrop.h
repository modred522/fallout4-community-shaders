#pragma once

#include <cstdint>
#include <d3d11.h>
#include <imgui.h>
#include <winrt/base.h>

#include <array>

namespace cs::ui
{
	// What lies behind the panel's text: the scene out of focus and in the dark. It keeps a copy of the frame and a blur
	// pyramid of it, made only while something of the interface shows, and draws from both inside the ImGui pass.
	class Backdrop
	{
	public:
		enum class Edge : std::uint8_t
		{
			kLeft,
			kRight,
			kBottom,
		};

		bool Initialize(ID3D11Device* a_device) noexcept;
		void Shutdown() noexcept;
		void ReleaseTargets() noexcept;

		// Takes the frame for this pass; false when the interface has to do without.
		bool Update(ID3D11Device* a_device, ID3D11DeviceContext* a_context, ID3D11Texture2D* a_backBuffer) noexcept;

		// The dark along one screen edge, solid as far as the content reaches and dissolving into the scene after that.
		void DrawEdge(ImDrawList* a_dl, Edge a_edge, float a_reach, float a_scale, float a_depth, float a_alpha) const noexcept;
		// An even piece of it, for badges, lists and the row in hand.
		void DrawPlate(ImDrawList* a_dl, const ImVec2& a_min, const ImVec2& a_max, float a_scale, float a_tint, float a_alpha) const noexcept;

		// Keeps the pixel shader inputs the draws touch beyond those the ImGui backend restores.
		class StateGuard
		{
		public:
			explicit StateGuard(ID3D11DeviceContext* a_context) noexcept;
			~StateGuard() noexcept;
			StateGuard(const StateGuard&) = delete;
			StateGuard& operator=(const StateGuard&) = delete;

		private:
			ID3D11DeviceContext* _context{};
			winrt::com_ptr<ID3D11Buffer> _buffer;
			winrt::com_ptr<ID3D11ShaderResourceView> _view;
			winrt::com_ptr<ID3D11SamplerState> _sampler;
		};

	private:
		static constexpr std::uint32_t kLevels = 6;

		struct alignas(16) StepCB
		{
			float invOutputSize[2];
			float tapStep[2];
		};

		struct alignas(16) LookCB
		{
			float axis[4]{};
			float ink[3]{};
			float tint{};
			float invScreen[2]{};
			float pixelsPerUnit{};
			float focus{};
			float reach{};
			float key{};
			float pad[2]{};
		};

		struct Look
		{
			const Backdrop* backdrop{};
			LookCB constants{};
		};

		bool EnsureTargets(ID3D11Device* a_device, std::uint32_t a_width, std::uint32_t a_height, DXGI_FORMAT a_format) noexcept;
		void Draw(ImDrawList* a_dl, const ImVec2& a_min, const ImVec2& a_max, const LookCB& a_look, float a_alpha) const noexcept;
		static void Bind(const ImDrawList* a_list, const ImDrawCmd* a_command);

		winrt::com_ptr<ID3D11ComputeShader> _stepCS;
		winrt::com_ptr<ID3D11PixelShader> _lookPS;
		winrt::com_ptr<ID3D11Buffer> _stepCB;
		winrt::com_ptr<ID3D11Buffer> _lookCB;
		winrt::com_ptr<ID3D11SamplerState> _linearClamp;

		winrt::com_ptr<ID3D11Texture2D> _frame;
		winrt::com_ptr<ID3D11ShaderResourceView> _frameSRV;
		winrt::com_ptr<ID3D11Texture2D> _pyramid;
		winrt::com_ptr<ID3D11ShaderResourceView> _pyramidSRV;
		std::array<winrt::com_ptr<ID3D11ShaderResourceView>, kLevels> _levelSRV;
		std::array<winrt::com_ptr<ID3D11UnorderedAccessView>, kLevels> _levelUAV;

		std::uint32_t _width{};
		std::uint32_t _height{};
		std::uint32_t _levels{};
		DXGI_FORMAT _format{ DXGI_FORMAT_UNKNOWN };
		bool _ready{};
		// Whether this pass has the frame.
		bool _live{};
	};
}
