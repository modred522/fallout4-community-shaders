#pragma once

#include "Menu/SettingField.h"

namespace cs
{
	class Feature;
}

namespace cs::weather_page
{
	// The CS menu's Weather page (the weather core's page): what shows now, changing the weather, time, the review
	// sequence and per-weather overrides, then the core's reading and the records. Indoors only time remains.
	void Draw();

	// A feature page's notes, per setting the current weather's layers set (the data packs, your overrides): the value
	// there and where it comes from. None indoors, where the layers do not apply.
	ui::FieldNotes OverrideNotes(Feature& a_feature);
}
