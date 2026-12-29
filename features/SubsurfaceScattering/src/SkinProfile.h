#pragma once

#include "Render/ShaderSubclassHooks.h"

namespace cs::features::subsurface_scattering
{
	// Resolves the Base race keywords; on failure every skin draw stays Base.
	void ResolveBaseRaceKeywords();

	// True when the skin draw belongs to a Human-profile race.
	[[nodiscard]] bool IsHumanSkinDraw(cs::engine::PrepassDrawContext& a_draw) noexcept;
	// 0 not human skin, 1 human skin, 2 a face draw of a vanilla-UV human head (the face tint region masks fit it).
	[[nodiscard]] float ClassifySkinDraw(cs::engine::PrepassDrawContext& a_draw) noexcept;
}
