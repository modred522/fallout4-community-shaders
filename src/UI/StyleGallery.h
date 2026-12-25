#pragma once

#include "UI/Widgets.h"

#include <d3d11.h>

#include <cstdint>
#include <string>
#include <string_view>

namespace cs::ui
{
	// The color styles as pictures: a grid on the color page, and large stills along the bottom of the screen that
	// leave the scene in view.
	class StyleGallery
	{
	public:
		static StyleGallery& Get() noexcept;

		// The style's still, without its size.
		[[nodiscard]] static widgets::StyleTile Tile(std::string_view a_id, ID3D11ShaderResourceView* a_atlas) noexcept;
		// A name short enough for a caption; a_fallback for styles without one.
		[[nodiscard]] static std::string ShortName(std::string_view a_id, bool a_zh, std::string_view a_fallback);

		void DrawGrid(ID3D11ShaderResourceView* a_atlas);
		// False when post processing is off and the strip has to close.
		[[nodiscard]] bool DrawStrip(ID3D11ShaderResourceView* a_atlas);
		void ShowActive() noexcept { _showActive = true; }

		// Applies the style before or after the current one.
		static void Step(int a_direction);

	private:
		StyleGallery() = default;

		[[nodiscard]] bool Shows(bool a_builtin, bool a_film) const noexcept;
		void DrawNaming(float a_width);

		int _filter{};  // 0 all, 1 grades, 2 film, 3 the user's own
		bool _showActive{ true };
		std::string _shownActive;
		bool _naming{};
		bool _focusName{};
		char _name[64]{};
	};
}
