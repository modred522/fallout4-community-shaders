// The weather core's game-independent parts (plans W1 and W2): packs, inheritance, the layering order, the held previous
// weather, the description and the shipped packs against the cloud classes they replaced. Included by
// FeatureConfigTests.cpp.

namespace
{
	std::filesystem::path FindPackDirectory()
	{
		for (auto dir = std::filesystem::current_path(); !dir.empty(); dir = dir.parent_path()) {
			const auto candidate = dir / "package" / "F4SE" / "Plugins" / "CommonwealthShaders" / "Weather";
			if (std::filesystem::exists(candidate))
				return candidate;
			if (dir == dir.parent_path())
				break;
		}
		return {};
	}

	// A load order as the packs' plugin lookup: a plugin's place in the list, nullopt when it is not in it.
	cs::weather::PluginLookup LoadOrder(std::vector<std::string_view> a_plugins)
	{
		return [plugins = std::move(a_plugins)](std::string_view a_plugin) -> std::optional<std::uint32_t> {
			const auto found = std::ranges::find(plugins, a_plugin);
			if (found == plugins.end())
				return std::nullopt;
			return static_cast<std::uint32_t>(found - plugins.begin());
		};
	}

	void TestWeatherCatalog()
	{
		using cs::weather::Catalog;
		using cs::weather::PackSource;
		CHECK(Catalog::NormalizeWeatherKey("0x0001D670E~Fallout4.esm") == "0x1d670e~fallout4.esm");
		CHECK(Catalog::NormalizeWeatherKey("1D670E~Fallout4.esm") == "0x1d670e~fallout4.esm");
		CHECK(Catalog::NormalizeWeatherKey("0x0~Fallout4.esm").empty() && Catalog::NormalizeWeatherKey("0x1~").empty() &&
			  Catalog::NormalizeWeatherKey("nope").empty() && Catalog::NormalizeWeatherKey("0x1000000~a.esp").empty());

		std::vector<PackSource> packs{
			{ "Zeta.toml",
				"[weathers.\"0x10~TEST.ESP\"]\nclouds = { coverage = 0.3 }\n"
				"[[review]]\nweather = \"0x10~Test.esp\"\nhour = 13.5\nlabel = \"A\"\n"
				"[[review]]\nweather = \"0x10~Test.esp\"\nhour = 25.0\n" },
			{ "Mods.toml",
				"[weathers.\"0x10~Test.esp\"]\ninherit = \"b\"\nclouds = { density = 300.0 }\n"
				"[weathers.\"0x11~Test.esp\"]\ninherit = \"missing\"\n"
				"[weathers.nope]\ninherit = \"a\"\n"
				"[weathers.\"0x12~Test.esp\"]\nclouds = 1\n" },
			{ "templates.toml",
				"[fallback]\nrainy = \"b\"\ndefault = \"a\"\nsunny = \"a\"\n"
				"[templates.a]\nclouds = { coverage = 0.1, type = 0.5 }\n"
				"[templates.b]\ninherit = \"a\"\nclouds = { coverage = 0.2 }\n"
				"[templates.c]\ninherit = \"d\"\n[templates.d]\ninherit = \"c\"\n" },
			{ "Broken.toml", "[templates.x\n" },
		};
		Catalog::SortPacks(packs);
		CHECK(packs[0].name == "templates.toml" && packs[1].name == "Broken.toml" && packs[2].name == "Mods.toml" && packs[3].name == "Zeta.toml");
		Catalog catalog;
		catalog.Load(packs);
		CHECK(catalog.Packs().size() == 3 && catalog.Generation() == 1);
		// Broken.toml, fallback.sunny, weathers.nope, the scalar block, the two looping templates, 0x11's missing template,
		// the built-in fallback's snow and cloudy, which this catalog lacks, and the review stop at 25 o'clock.
		for (const auto& warning : catalog.Warnings())
			std::cout << "  expected warning: " << warning << '\n';
		CHECK(catalog.Warnings().size() == 10);
		CHECK(catalog.Review().size() == 1 && catalog.Review()[0].weather == "0x10~test.esp" && catalog.Review()[0].hour == 13.5f && catalog.Review()[0].label == "A");

		const auto resolved = catalog.Resolve("0x10~test.esp", 0);
		CHECK(resolved.templateName == "b" && resolved.templateOrigin == "Mods.toml");
		CHECK(resolved.levels.size() == 3 && resolved.levels[0].identity == "@a" && resolved.levels[1].identity == "@b" && resolved.levels[2].identity == "0x10~test.esp");
		const auto& own = resolved.levels[2];
		CHECK(own.blocks["clouds"]["coverage"].value<double>() == 0.3 && own.blocks["clouds"]["density"].value<double>() == 300.0);
		CHECK(own.fieldPacks.at("clouds.coverage") == "Zeta.toml" && own.fieldPacks.at("clouds.density") == "Mods.toml");
		// No entry, or an entry whose template no pack defines: the flags pick the template.
		CHECK(catalog.Resolve("0x99~test.esp", cs::weather::flags::kRainy).templateName == "b");
		const auto unknown = catalog.Resolve("0x99~test.esp", cs::weather::flags::kPleasant);
		CHECK(unknown.templateName == "a" && unknown.templateOrigin == "flags" && unknown.levels.size() == 1);
		const auto missing = catalog.Resolve("0x11~test.esp", 0);
		CHECK(missing.templateName == "a" && missing.templateOrigin == "flags" && missing.levels.size() == 2);
		// The built-in fallback names templates this catalog lacks: no levels, no crash.
		CHECK(catalog.Resolve("0x99~test.esp", cs::weather::flags::kSnow).levels.empty());
		const auto loop = catalog.ResolveTemplate("c");
		CHECK(loop.levels.size() == 2);
	}

	// [pack] requires (W2.5 step 3): a weather mod's pack applies only with its plugins loaded, after the packs without
	// [pack] and in its plugins' load order, so it can retemplate the base game's records the mod overrides without
	// touching a game without it, whatever its file is called.
	void TestWeatherPackRequires()
	{
		using cs::weather::Catalog;
		using cs::weather::PackSource;
		std::vector<PackSource> packs{
			{ "Templates.toml", "[templates.clear]\nclouds = { coverage = 0.0 }\n[templates.fair]\nclouds = { coverage = 0.2 }\n[templates.cloudy]\nclouds = { coverage = 0.5 }\n" },
			{ "Fallout4.toml", "[weathers.\"0x1d670e~Fallout4.esm\"]\ninherit = \"fair\"\n[weathers.\"0x1c8556~Fallout4.esm\"]\ninherit = \"fair\"\n" },
			{ "Review.toml", "[[review]]\nweather = \"0x1d670e~Fallout4.esm\"\nhour = 12.0\n" },
			{ "NAC.toml", "[pack]\nrequires = \"NAC.esp\"\n[weathers.\"0x1d670e~Fallout4.esm\"]\ninherit = \"clear\"\n[[review]]\nweather = \"0x9111~NAC.esp\"\nhour = 13.0\n" },
			// Before Fallout4.toml by name, but it names a plugin, so it applies after it.
			{ "ABC.toml", "[pack]\nrequires = \"ABC.esp\"\n[weathers.\"0x1d670e~Fallout4.esm\"]\ninherit = \"cloudy\"\n[weathers.\"0x1c8556~Fallout4.esm\"]\ninherit = \"cloudy\"\n" },
			{ "Pair.toml", "[pack]\nrequires = [\"NAC.esp\", \"Other.esp\"]\n[weathers.\"0x10~Other.esp\"]\ninherit = \"clear\"\n" },
			// Headers that cannot be read: skipped everywhere, so a misspelled requires never applies a mod's pack to every game.
			{ "Bad.toml", "pack = \"NAC.esp\"\n[weathers.\"0x1c8556~Fallout4.esm\"]\ninherit = \"clear\"\n" },
			{ "Typo.toml", "[pack]\nrequire = \"NAC.esp\"\n[weathers.\"0x1c8556~Fallout4.esm\"]\ninherit = \"clear\"\n" },
			{ "List.toml", "[pack]\nrequires = [\"NAC.esp\", 5]\n[weathers.\"0x1c8556~Fallout4.esm\"]\ninherit = \"clear\"\n" },
		};
		Catalog::SortPacks(packs);
		const auto countWarnings = [](const Catalog& a_catalog, std::string_view a_text) {
			return std::ranges::count_if(a_catalog.Warnings(), [&](const std::string& a_warning) { return a_warning.find(a_text) != std::string::npos; });
		};
		// The base game alone: the three packs that name plugins are skipped and the base game's packs decide. The packs
		// whose [pack] cannot be read warn and are not used.
		Catalog vanilla;
		vanilla.Load(packs, LoadOrder({ "Fallout4.esm" }));
		CHECK(vanilla.Packs().size() == 3 && vanilla.Skipped().size() == 3);
		CHECK(vanilla.Skipped()[0].name == "ABC.toml" && vanilla.Skipped()[0].missing == "ABC.esp");
		CHECK(vanilla.Skipped()[2].name == "Pair.toml" && vanilla.Skipped()[2].missing == "NAC.esp, Other.esp");
		CHECK(vanilla.Resolve("0x1d670e~fallout4.esm", 0).templateName == "fair" && vanilla.Review().size() == 1);
		CHECK(vanilla.Resolve("0x1c8556~fallout4.esm", 0).templateName == "fair");
		CHECK(countWarnings(vanilla, "Bad.toml: skipped, expected a [pack] table") == 1);
		CHECK(countWarnings(vanilla, "Typo.toml: skipped, pack.require: unknown field") == 1);
		CHECK(countWarnings(vanilla, "List.toml: skipped, pack.requires: expected") == 1);
		// With NAC: NAC.toml applies after Fallout4.toml and Review.toml, so it wins and its stop comes after theirs.
		Catalog nac;
		nac.Load(packs, LoadOrder({ "Fallout4.esm", "NAC.esp" }));
		CHECK(nac.Packs().size() == 4 && nac.Packs().back() == "NAC.toml");
		CHECK(nac.Skipped().size() == 2 && nac.Skipped()[1].missing == "Other.esp");
		const auto resolved = nac.Resolve("0x1d670e~fallout4.esm", 0);
		CHECK(resolved.templateName == "clear" && resolved.templateOrigin == "NAC.toml");
		CHECK(nac.Review().size() == 2 && nac.Review()[0].pack == "Review.toml" && nac.Review()[1].pack == "NAC.toml");
		// Two mods: where both list a record, the one later in the load order wins.
		Catalog abcLast;
		abcLast.Load(packs, LoadOrder({ "Fallout4.esm", "NAC.esp", "ABC.esp" }));
		CHECK(abcLast.Resolve("0x1d670e~fallout4.esm", 0).templateName == "cloudy");
		Catalog nacLast;
		nacLast.Load(packs, LoadOrder({ "Fallout4.esm", "ABC.esp", "NAC.esp" }));
		CHECK(nacLast.Resolve("0x1d670e~fallout4.esm", 0).templateName == "clear" && nacLast.Resolve("0x1c8556~fallout4.esm", 0).templateName == "cloudy");
		// No lookup: every plugin counts as loaded, at one place, so the packs that name plugins keep their name order. The
		// unreadable headers still skip their packs.
		Catalog all;
		all.Load(packs);
		CHECK(all.Packs().size() == 6 && all.Skipped().empty() && all.Resolve("0x1d670e~fallout4.esm", 0).templateName == "clear");
		CHECK(countWarnings(all, ": skipped, ") == 3);
	}

	void TestWeatherLayering()
	{
		namespace ibl = cs::features::image_based_lighting;
		using Block = cs::weather::Block<std::remove_cv_t<decltype(ibl::kWeatherSchema)>>;
		cs::weather::Catalog catalog;
		const std::vector<cs::weather::PackSource> packs{
			{ "Templates.toml", "[fallback]\nrainy = \"a\"\nsnowy = \"a\"\ncloudy = \"a\"\ndefault = \"a\"\n[templates.a]\nibl = { SkyIBLScale = 2.0, EnvIBLScale = 0.5, Unknown = 1.0, FogAmount = 'x' }\n" },
			{ "Test.toml", "[weathers.\"0x10~Test.esp\"]\ninherit = \"a\"\nibl = { SkyIBLScale = 3.0 }\n[weathers.\"0x11~Test.esp\"]\ninherit = \"a\"\n" },
		};
		catalog.Load(packs);
		CHECK(catalog.Warnings().empty());
		std::string error;
		Block block{ "ibl", ibl::kWeatherSchema, ibl::kWeatherVariables };
		const auto edits = toml::parse(
			"\"@a\" = { __enabled = true, SkyIBLScale = 5.0 }\n"
			"\"0x10~Test.esp\" = { __enabled = true, EnvIBLScale = 0.25 }\n");
		CHECK(block.Configure(&edits, error));
		const ibl::Settings base{};
		const auto with = catalog.Resolve("0x10~test.esp", 0), without = catalog.Resolve("0x11~test.esp", 0);
		// The weather's own pack value beats your template edit; your weather edit beats both.
		const auto own = block.Layer(base, with, "0x10~test.esp", catalog.Generation());
		CHECK(own.SkyIBLScale == 3.0f && own.EnvIBLScale == 0.25f);
		const auto inherited = block.Layer(base, without, "0x11~test.esp", catalog.Generation());
		CHECK(inherited.SkyIBLScale == 5.0f && inherited.EnvIBLScale == 0.5f && inherited.FogAmount == base.FogAmount);
		// The packs' bad fields are skipped, each once per generation.
		CHECK(block.Warnings().size() == 2);
		// The editor's base values leave out the edits of the identity being edited.
		CHECK(block.Layer(base, with, "0x10~test.esp", catalog.Generation(), "0x10~test.esp").EnvIBLScale == 0.5f);
		CHECK(block.Layer(base, catalog.ResolveTemplate("a"), "@a", catalog.Generation(), "@a").SkyIBLScale == 2.0f);
		// A transition blends the layered values.
		CHECK(block.Evaluate(base, nullptr, "", &without, "0x11~test.esp", 1.0f, catalog.Generation()).SkyIBLScale == 5.0f);
		CHECK(block.Evaluate(base, &without, "0x11~test.esp", &with, "0x10~test.esp", 0.5f, catalog.Generation()).SkyIBLScale == 4.0f);
		// A reload goes on from the old generation (weather::LoadPacks loads into a copy of the catalog), so the block
		// drops the pack values it cached.
		auto reloaded = catalog;
		const std::vector<cs::weather::PackSource> changed{ packs[0], { "Test.toml", "[weathers.\"0x10~Test.esp\"]\ninherit = \"a\"\nibl = { SkyIBLScale = 6.0 }\n" } };
		reloaded.Load(changed);
		CHECK(reloaded.Generation() == catalog.Generation() + 1);
		CHECK(block.Layer(base, reloaded.Resolve("0x10~test.esp", 0), "0x10~test.esp", reloaded.Generation()).SkyIBLScale == 6.0f);
		// "@Template" keys normalize; malformed ones are refused.
		const auto edit = toml::parse("__enabled = true\nSkyIBLScale = 1.5\n");
		CHECK(block.Set("@A", &edit, error) && block.IsActive("@a") && !block.Set("@a-b", &edit, error));
		// Each value's top layer, for the Weather page and the feature pages' notes; it needs the core's context.
		CHECK(block.Origins("0x10~test.esp").empty());
		const auto generation = catalog.Generation();
		block.SetContext({ .base = [] { return ibl::Settings{}; },
			.resolve = [&](std::string_view a_identity) -> std::optional<std::pair<cs::weather::Resolved, std::size_t>> {
				if (a_identity.starts_with('@'))
					return std::pair{ catalog.ResolveTemplate(a_identity.substr(1)), generation };
				return std::pair{ catalog.Resolve(a_identity, 0), generation };
			} });
		const auto matches = [](const cs::weather::Origin& a_origin, std::string_view a_key, std::string_view a_identity, std::string_view a_pack, std::string_view a_value) {
			return a_origin.key == a_key && a_origin.identity == a_identity && a_origin.pack == a_pack && a_origin.value == a_value;
		};
		// The weather's own pack value beats your template override (now SkyIBLScale 1.5); your weather override wins;
		// registration order.
		const auto origins = block.Origins("0x10~Test.esp");
		CHECK(origins.size() == 2 && matches(origins[0], "EnvIBLScale", "0x10~test.esp", "", "0.25") && matches(origins[1], "SkyIBLScale", "0x10~test.esp", "Test.toml", "3.0"));
		// Without your overrides of the weather its template's pack value shows; a weather without values of its own
		// inherits your template override.
		const auto withoutYours = block.Origins("0x10~test.esp", "0x10~test.esp");
		CHECK(withoutYours.size() == 2 && matches(withoutYours[0], "EnvIBLScale", "@a", "Templates.toml", "0.5") && matches(withoutYours[1], "SkyIBLScale", "0x10~test.esp", "Test.toml", "3.0"));
		const auto plain = block.Origins("0x11~test.esp");
		CHECK(plain.size() == 2 && matches(plain[0], "EnvIBLScale", "@a", "Templates.toml", "0.5") && matches(plain[1], "SkyIBLScale", "@a", "", "1.5"));
		const auto ofTemplate = block.Origins("@a", "@a");
		CHECK(ofTemplate.size() == 2 && matches(ofTemplate[0], "EnvIBLScale", "@a", "Templates.toml", "0.5") && matches(ofTemplate[1], "SkyIBLScale", "@a", "Templates.toml", "2.0"));
	}

	// A feature's several blocks as one set of overrides (the Weather page, step 3): one table per weather, each block
	// taking its own variables; every block's variable list names fields of its schema; only variables blend.
	// The Weather page's kinds (weather framework W3.7): every art and old-path variable is one of its block's, of one kind
	// only, and a group asks the block that has the variable.
	void TestWeatherVariableKinds()
	{
		namespace ibl = cs::features::image_based_lighting;
		namespace atmosphere = cs::features::atmosphere;
		using cs::weather::VariableKind;
		const auto within = [](const auto& a_list, const auto& a_variables) {
			return std::ranges::all_of(a_list, [&](std::string_view a_key) { return std::ranges::find(a_variables, a_key) != a_variables.end(); });
		};
		CHECK(within(atmosphere::kWeatherArtVariables, atmosphere::kWeatherVariables));
		CHECK(within(cs::weather::kDescriptionArtVariables, cs::weather::kDescriptionVariables));
		const cs::weather::Block<std::remove_cv_t<decltype(atmosphere::kSchema)>> sky{ "atmosphere", atmosphere::kSchema, atmosphere::kWeatherVariables,
			{ .art = atmosphere::kWeatherArtVariables } };
		CHECK(sky.KindOf("SkyBrightness") == VariableKind::kArt && sky.KindOf("GroundAlbedo") == VariableKind::kPhysical);
		cs::weather::Block<std::remove_cv_t<decltype(ibl::kWeatherSchema)>> light{ "ibl", ibl::kWeatherSchema, ibl::kWeatherVariables, { .rest = VariableKind::kArt } };
		cs::weather::Block<std::remove_cv_t<decltype(cs::weather::kDescriptionSchema)>> clouds{ "description", cs::weather::kDescriptionSchema, cs::weather::kDescriptionVariables,
			{ .art = cs::weather::kDescriptionArtVariables } };
		const cs::weather::Group group{ &light, &clouds };
		CHECK(group.KindOf("SkyIBLScale") == VariableKind::kArt && group.KindOf("LowCoverage") == VariableKind::kPhysical && group.KindOf("AuthoredSky") == VariableKind::kArt);
	}

	void TestWeatherGroup()
	{
		namespace ibl = cs::features::image_based_lighting;
		namespace atmosphere = cs::features::atmosphere;
		namespace post = cs::features::post_processing;
		using Light = cs::weather::Block<std::remove_cv_t<decltype(ibl::kWeatherSchema)>>;
		using Clouds = cs::weather::Block<std::remove_cv_t<decltype(cs::weather::kDescriptionSchema)>>;
		// Variables() drops a name its schema lacks, so each list must resolve in full.
		const cs::weather::Block<std::remove_cv_t<decltype(atmosphere::kSchema)>> sky{ "atmosphere", atmosphere::kSchema, atmosphere::kWeatherVariables };
		const cs::weather::Block<std::remove_cv_t<decltype(post::kSchema)>> grading{ "postprocessing", post::kSchema, post::kWeatherVariables };
		const Light lightVariables{ "ibl", ibl::kWeatherSchema, ibl::kWeatherVariables };
		const Clouds descriptionVariables{ "description", cs::weather::kDescriptionSchema, cs::weather::kDescriptionVariables };
		CHECK(sky.Variables().size() == atmosphere::kWeatherVariables.size() && grading.Variables().size() == post::kWeatherVariables.size());
		CHECK(lightVariables.Variables().size() == ibl::kWeatherVariables.size());
		CHECK(descriptionVariables.Variables().size() == cs::weather::kDescriptionVariables.size());

		Light light{ "ibl", ibl::kWeatherSchema, ibl::kWeatherVariables };
		Clouds clouds{ "description", cs::weather::kDescriptionSchema, cs::weather::kDescriptionVariables };
		cs::weather::Group group{ &light, &clouds };
		CHECK(group.Variables().size() == ibl::kWeatherVariables.size() + cs::weather::kDescriptionVariables.size());
		std::string error;
		const auto edits = toml::parse(
			"\"0x10~Test.esp\" = { __enabled = true, SkyIBLScale = 2.0, LowCoverage = 0.5, Unknown = 1.0 }\n"
			"\"@a\" = { __enabled = false, LowDensity = 300.0 }\n"
			"\"0x11~Test.esp\" = { __enabled = true }\n");
		CHECK(group.Configure(&edits, error));
		// The unknown variable is dropped once, by the group.
		CHECK(group.Warnings().size() == 1);
		CHECK(light.IsActive("0x10~test.esp") && clouds.IsActive("0x10~test.esp") && !light.Get("@a") && clouds.Get("@a") && !group.IsActive("@a"));
		const auto both = group.Get("0x10~Test.esp");
		CHECK(both && both->size() == 3 && (*both)["SkyIBLScale"].value<double>() == 2.0 && (*both)["LowCoverage"].value<double>() == 0.5 &&
			  (*both)[cs::weather::kEnabledKey].value<bool>() == true);
		// An entry without variables stays, in the first block.
		CHECK(light.Get("0x11~test.esp") && group.Get("0x11~test.esp")->size() == 1);
		// One file table per weather.
		const auto serialized = group.Serialize();
		CHECK(serialized.size() == 3 && serialized["0x10~test.esp"]["LowCoverage"].value<double>() == 0.5 && serialized["0x10~test.esp"]["SkyIBLScale"].value<double>() == 2.0);
		// An edit gives each block its variables: the light block's share goes, the description's changes.
		const auto edit = toml::parse("__enabled = true\nLowCoverage = 0.25\n");
		CHECK(group.Set("0x10~test.esp", &edit, error) && !light.Get("0x10~test.esp") && clouds.Get("0x10~test.esp"));
		CHECK(group.Get("0x10~test.esp")->size() == 2 && (*group.Get("0x10~test.esp"))["LowCoverage"].value<double>() == 0.25);
		// A variable no block has fails the edit and changes nothing; a value a block refuses rolls the others back.
		const auto unknown = toml::parse("__enabled = true\nLowCoverage = 0.75\nNope = 1.0\n");
		CHECK(!group.Set("0x10~test.esp", &unknown, error) && (*group.Get("0x10~test.esp"))["LowCoverage"].value<double>() == 0.25);
		const auto refused = toml::parse("__enabled = true\nSkyIBLScale = 3.0\nLowCoverage = 'x'\n");
		CHECK(!group.Set("0x10~test.esp", &refused, error) && !light.Get("0x10~test.esp") && (*group.Get("0x10~test.esp"))["LowCoverage"].value<double>() == 0.25);
		// Removing the weather removes it from every block.
		CHECK(group.Set("0x10~test.esp", nullptr, error) && !group.Get("0x10~test.esp") && !group.IsActive("0x10~test.esp"));

		// Mid-transition only the variables blend (numbers along it, switches past half); an edit of another setting
		// applies at once.
		Light blend{ "ibl", ibl::kWeatherSchema, ibl::kWeatherVariables };
		const auto weathers = toml::parse("\"0x20~Test.esp\" = { __enabled = true, SkyIBLScale = 3.0, EnableIBL = false }\n");
		CHECK(blend.Configure(&weathers, error));
		ibl::Settings base{};
		const auto quarter = blend.Evaluate(base, "0x21~test.esp", "0x20~test.esp", 0.25f);
		CHECK(quarter.SkyIBLScale == 1.5f && quarter.EnableIBL);
		base.DALCMode = 0;
		const auto half = blend.Evaluate(base, "0x21~test.esp", "0x20~test.esp", 0.5f);
		CHECK(half.DALCMode == 0 && half.SkyIBLScale == 2.0f && half.EnableIBL);
		const auto late = blend.Evaluate(base, "0x21~test.esp", "0x20~test.esp", 0.75f);
		CHECK(late.SkyIBLScale == 2.5f && !late.EnableIBL);
		// An edit reaches the file as the shortest decimal of each float (0.6, not 0.6000000238418579) and reads back as the
		// same float.
		CHECK(cs::feature_config::TomlDouble(0.6f) == 0.6 && cs::feature_config::TomlDouble(2.0f) == 2.0 && cs::feature_config::TomlDouble(0.1f) == 0.1);
		for (const float value : { 1.0f / 3.0f, 3.14159265f, 1e-7f, 123456.789f, -0.35f, 16777217.0f })
			CHECK(static_cast<float>(cs::feature_config::TomlDouble(value)) == value);
	}

	// The weather description (W2): the genera are choices by name (an unknown one is refused), the schema view lists their
	// options for the editor, a genus switches halfway through a transition while the amounts blend, and the W2 photo
	// layers read only their own genus.
	void TestWeatherDescription()
	{
		using cs::weather::Description;
		using Block = cs::weather::Block<std::remove_cv_t<decltype(cs::weather::kDescriptionSchema)>>;
		const auto view = cs::settings::MakeSchemaView(cs::weather::kDescriptionSchema);
		CHECK(view.size() == cs::weather::kDescriptionVariables.size());
		const auto low = std::ranges::find(view, std::string("LowGenus"), &cs::settings::FieldView::key);
		const auto coverage = std::ranges::find(view, std::string("LowCoverage"), &cs::settings::FieldView::key);
		CHECK(low != view.end() && low->choices.size() == cs::weather::kLowGenera.size() && low->choices[2] == "stratocumulus");
		CHECK(coverage != view.end() && coverage->choices.empty());
		CHECK(cs::weather::GenusName(cs::weather::kHighGenera, cs::weather::HighGenus::kCirrostratus) == "cirrostratus");

		Block block{ "description", cs::weather::kDescriptionSchema, cs::weather::kDescriptionVariables };
		std::string error;
		const auto edits = toml::parse(
			"\"0x30~Test.esp\" = { __enabled = true, LowGenus = \"stratus\", LowCoverage = 1.0, MiddleGenus = \"altostratus\", MiddleCoverage = 0.6 }\n"
			"\"0x31~Test.esp\" = { __enabled = true, LowGenus = \"cumulus\", LowCoverage = 0.2, HighCoverage = 0.0 }\n");
		CHECK(block.Configure(&edits, error) && block.Warnings().empty());
		const auto bad = toml::parse("__enabled = true\nLowGenus = \"cumulonimbuss\"\n");
		CHECK(!block.Set("0x32~test.esp", &bad, error) && !block.Get("0x32~test.esp"));
		const Description base{};
		const auto quarter = block.Evaluate(base, "0x31~test.esp", "0x30~test.esp", 0.25f);
		CHECK(quarter.lowGenus == cs::weather::LowGenus::kCumulus && quarter.lowCoverage == std::lerp(0.2f, 1.0f, 0.25f));
		CHECK(quarter.middleGenus == cs::weather::MiddleGenus::kAltocumulus && quarter.middleCoverage == std::lerp(base.middleCoverage, 0.6f, 0.25f));
		const auto late = block.Evaluate(base, "0x31~test.esp", "0x30~test.esp", 0.75f);
		CHECK(late.lowGenus == cs::weather::LowGenus::kStratus && late.middleGenus == cs::weather::MiddleGenus::kAltostratus);
		CHECK(late.highCoverage == std::lerp(0.0f, 0.4f, 0.75f));
		// Altostratus is not altocumulus: past half the altocumulus share is 0 and altostratus holds the middle coverage.
		constexpr auto kAc = static_cast<std::size_t>(cs::weather::UpperGenus::kAltocumulus);
		constexpr auto kAs = static_cast<std::size_t>(cs::weather::UpperGenus::kAltostratus);
		constexpr auto kCi = static_cast<std::size_t>(cs::weather::UpperGenus::kCirrus);
		CHECK(cs::weather::UpperGeneraOf(quarter).share[kAc] == quarter.middleCoverage && cs::weather::UpperGeneraOf(late).share[kAc] == 0.0f);
		CHECK(cs::weather::UpperGeneraOf(late).share[kAs] == late.middleCoverage && cs::weather::UpperGeneraOf(late).share[kCi] == late.highCoverage);
		// Edits are written with the genus's name.
		const auto serialized = block.Serialize();
		CHECK(serialized["0x30~test.esp"]["LowGenus"].value<std::string>() == "stratus");
	}

	// The air (W3.1): the record's fog and wind as the description's physical parameters, the record level under the
	// templates and your edits, and the wind turning the short way round through a transition.
	void TestWeatherAir()
	{
		using cs::weather::Air;
		using cs::weather::Description;
		const auto near = [](float a_value, float a_expected) { return std::abs(a_value - a_expected) <= 1e-3f * (std::max)(1.0f, std::abs(a_expected)); };
		// The base game's clear sky reaches half by 37089 units by day and 25524 at night.
		const Air clear{ 37089.0f, 25524.0f, 0, 0 };
		const auto hazy = cs::weather::ReadAirParameters(Air{ 18544.5f, 1000.0f, 255, 64 }, &clear);
		CHECK(near(hazy.visibility, 0.5f) && hazy.visibilityNight == 0.125f);
		// The record's wind moved the clouds at 4 to 20 m/s at their 1.5 km base: 2.05 times the 10 m wind.
		CHECK(near(hazy.windSpeed, 20.0f / std::pow(150.0f, 1.0f / 7.0f)) && near(hazy.windDirection, 90.0f));
		const auto calm = cs::weather::ReadAirParameters(Air{ 90000.0f, 0.0f, 0, 0 }, &clear);
		CHECK(near(calm.visibility, 4.0f / 3.0f) && calm.visibilityNight == 1.0f && near(calm.windSpeed, 4.0f / std::pow(150.0f, 1.0f / 7.0f)));
		CHECK(cs::weather::ReadAirParameters(Air{ 18544.5f, 1000.0f, 0, 0 }, nullptr).visibility == 1.0f);
		// W3.3: from the fog curve's extinction (FogFit.h) instead. NAC's clear sky fits 0.392 per km and a 0.25 veil, its
		// fog weather 0.574 and a 1.2 veil: the air 1.46 times the clear sky's, where the half distance (20 m, inside the
		// veil) gave eight times.
		const auto curve = cs::weather::fog::FitCurve(980.0f, 600000.0f, 0.32f, 0.85f);
		CHECK(near(curve.veil, 0.25f) && std::abs(curve.sigma - 0.392f) < 0.01f);
		const Air clearAir{ 70000.0f, 70000.0f, 0, 0, 0.392f, 0.392f };
		const auto foggy = cs::weather::ReadAirParameters(Air{ 1400.0f, 1400.0f, 0, 0, 0.574f, 0.0f }, &clearAir, true);
		CHECK(near(foggy.visibility, 0.392f / 0.574f) && foggy.visibilityNight == 1.0f);
		CHECK(near(cs::weather::ReadAirParameters(Air{ 1400.0f, 1400.0f, 0, 0, 0.574f, 0.574f }, &clearAir, false).visibility, 0.125f));
		// Within 0.05 to 1.33: the base game's radiation storm (28.6 per km) against its clear sky (0.761).
		CHECK(cs::weather::ReadAirParameters(Air{ 0.0f, 0.0f, 0, 0, 28.6f, 0.1f }, &clearAir, true).visibility == 0.05f);
		CHECK(near(cs::weather::ReadAirParameters(Air{ 0.0f, 0.0f, 0, 0, 28.6f, 0.1f }, &clearAir, true).visibilityNight, 4.0f / 3.0f));
		Description air{};
		air.windSpeed = 4.0f;
		air.visibility = 1.0f;
		air.visibilityNight = 0.5f;
		CHECK(near(cs::weather::WindAt(air, 1.5f), 4.0f * std::pow(150.0f, 1.0f / 7.0f)) && near(cs::weather::WindAt(air, 0.0f), 4.0f));
		CHECK(cs::weather::VisibilityAt(air, 0.0f) == 0.5f && cs::weather::VisibilityAt(air, 1.0f) == 1.0f && near(cs::weather::VisibilityAt(air, 0.5f), 0.75f));

		using Block = cs::weather::Block<std::remove_cv_t<decltype(cs::weather::kDescriptionSchema)>>;
		Block block{ "description", cs::weather::kDescriptionSchema, cs::weather::kDescriptionVariables };
		// The record level: 0x40 reads hazy and windy from its record, 0x41 too but your edit sets its visibility.
		block.SetRecordLevel([](std::string_view a_identity, Description& a_values) -> std::vector<std::string_view> {
			if (a_identity != "0x40~test.esp" && a_identity != "0x41~test.esp")
				return {};
			a_values.visibility = 0.25f;
			a_values.windSpeed = 6.0f;
			a_values.windDirection = a_identity == "0x40~test.esp" ? 350.0f : 10.0f;
			return { "Visibility", "WindSpeed", "WindDirection" };
		});
		block.SetContext({ .base = [] { return Description{}; }, .resolve = [](std::string_view) {
							  return std::optional<std::pair<cs::weather::Resolved, std::size_t>>{ std::pair{ cs::weather::Resolved{}, std::size_t{ 0 } } };
						  } });
		std::string error;
		const auto edits = toml::parse("\"0x41~Test.esp\" = { __enabled = true, Visibility = 0.9 }\n");
		CHECK(block.Configure(&edits, error) && block.Warnings().empty());
		const auto own = block.Evaluate(Description{}, "", "0x40~test.esp", 1.0f);
		CHECK(own.visibility == 0.25f && own.windSpeed == 6.0f && own.windDirection == 350.0f && own.visibilityNight == 1.0f);
		// From 350 to 10 degrees the wind passes north, not south; the other fields blend straight.
		const auto half = block.Evaluate(Description{}, "0x40~test.esp", "0x41~test.esp", 0.5f);
		CHECK((near(half.windDirection, 0.0f) || near(half.windDirection, 360.0f)) && near(half.visibility, 0.575f));
		const auto edited = block.Evaluate(Description{}, "0x40~test.esp", "0x41~test.esp", 1.0f);
		CHECK(edited.visibility == 0.9f && near(edited.windDirection, 10.0f));
		const auto quarter = block.Evaluate(Description{}, "0x41~test.esp", "0x40~test.esp", 0.25f);
		CHECK(near(quarter.windDirection, 5.0f));
		// The editor names the record as the values' origin; your edit wins over it.
		const auto origins = block.Origins("0x41~test.esp");
		const auto origin = [&](std::string_view a_key) { return std::ranges::find(origins, a_key, &cs::weather::Origin::key); };
		CHECK(origin("WindSpeed") != origins.end() && origin("WindSpeed")->pack == cs::weather::kRecordOrigin);
		CHECK(origin("Visibility") != origins.end() && origin("Visibility")->pack.empty());
		// Templates have no record.
		CHECK(block.Evaluate(Description{}, "", "@fair", 1.0f).windSpeed == 0.0f);
	}

	// The middle and high clouds by genus (W3.6): an optical depth of 0 takes the genus's typical one, and through a transition
	// each genus's share blends on its own while a genus in both weathers blends its optical depth.
	void TestUpperGenera()
	{
		using cs::weather::Description;
		using cs::weather::UpperGenus;
		constexpr auto ac = static_cast<std::size_t>(UpperGenus::kAltocumulus), as = static_cast<std::size_t>(UpperGenus::kAltostratus);
		constexpr auto ci = static_cast<std::size_t>(UpperGenus::kCirrus), cst = static_cast<std::size_t>(UpperGenus::kCirrostratus);
		Description fair{};
		const auto fairGenera = cs::weather::UpperGeneraOf(fair);
		CHECK(fairGenera.share[ac] == fair.middleCoverage && fairGenera.opticalDepth[ac] == 2.0f && fairGenera.share[ci] == fair.highCoverage && fairGenera.opticalDepth[ci] == 0.8f);
		CHECK(fairGenera.share[as] == 0.0f && fairGenera.opticalDepth[as] == 0.0f && fairGenera.opticalDepth[cst] == 0.0f);
		Description veiled{};
		veiled.middleGenus = cs::weather::MiddleGenus::kAltostratus;
		veiled.middleCoverage = 0.9f;
		veiled.highGenus = cs::weather::HighGenus::kCirrostratus;
		veiled.highCoverage = 0.6f;
		veiled.highOpticalDepth = 0.5f;
		const auto veiledGenera = cs::weather::UpperGeneraOf(veiled);
		CHECK(veiledGenera.share[as] == 0.9f && veiledGenera.opticalDepth[as] == 6.0f && veiledGenera.share[ac] == 0.0f && veiledGenera.opticalDepth[cst] == 0.5f);
		const auto halfway = cs::weather::Blend(fairGenera, veiledGenera, 0.5f);
		CHECK(std::abs(halfway.share[ac] - 0.5f * fair.middleCoverage) < 1e-6f && std::abs(halfway.share[as] - 0.45f) < 1e-6f);
		CHECK(halfway.opticalDepth[ac] == 2.0f && halfway.opticalDepth[as] == 6.0f && halfway.opticalDepth[cst] == 0.5f);
		Description thick = fair;
		thick.middleOpticalDepth = 4.0f;
		CHECK(cs::weather::Blend(fairGenera, cs::weather::UpperGeneraOf(thick), 0.25f).opticalDepth[ac] == 2.5f);
		// The ice genera's pristine crystals: typical by genus, the description's where set, none for the middle genera.
		CHECK(fairGenera.pristine[ci] == 0.1f && fairGenera.pristine[ac] == 0.0f && veiledGenera.pristine[cst] == 0.2f && veiledGenera.pristine[ci] == 0.0f);
		Description halo = veiled;
		halo.highPristineCrystals = 0.6f;
		CHECK(cs::weather::UpperGeneraOf(halo).pristine[cst] == 0.6f);
		CHECK(std::abs(cs::weather::Blend(veiledGenera, cs::weather::UpperGeneraOf(halo), 0.5f).pristine[cst] - 0.4f) < 1e-6f);
		CHECK(halfway.pristine[ci] == 0.1f && halfway.pristine[cst] == 0.2f);
	}

	// The engine's color times read back from its blends (W2 step 2): every type agrees on the two times, the last weather's
	// colors constrain them too, colors from elsewhere give no phase, and times with the same colors keep the previous
	// phase or follow the day's order.
	void TestDayPhase()
	{
		using cs::weather::ColorBlendCall;
		using cs::weather::ColorTable;
		using cs::weather::DayPhase;
		using cs::weather::kNoTime;
		constexpr std::uint8_t kSunrise = 0, kDay = 1, kNight = 3, kEarlySunrise = 4, kEarlySunset = 6;
		// Every type and time its own color; the last weather's differ from the current's.
		const auto table = [](std::uint32_t a_seed) {
			ColorTable result{};
			for (std::size_t type = 0; type < cs::weather::kColorTypes; ++type) {
				for (std::size_t time = 0; time < cs::weather::kColorTimes; ++time)
					result[type][time] = a_seed + static_cast<std::uint32_t>(type * 16 + time);
			}
			return result;
		};
		const auto current = table(0x10000);
		const auto last = table(0x20000);
		const auto calls = [](const ColorTable& a_current, const ColorTable* a_last, std::uint8_t a_first, std::uint8_t a_second, float a_weight, float a_pct) {
			std::vector<ColorBlendCall> result;
			for (std::size_t type = 0; type < cs::weather::kColorTypes; ++type) {
				ColorBlendCall call{ .type = static_cast<std::uint8_t>(type) };
				call.colors = { a_current[type][a_first], a_current[type][a_second], a_last ? (*a_last)[type][a_first] : 0u, a_last ? (*a_last)[type][a_second] : 0u };
				call.weights = { a_pct * (1.0f - a_weight), a_pct * a_weight, a_last ? (1.0f - a_pct) * (1.0f - a_weight) : 0.0f, a_last ? (1.0f - a_pct) * a_weight : 0.0f };
				result.push_back(call);
			}
			return result;
		};
		const auto near = [](float a_left, float a_right) { return std::abs(a_left - a_right) < 1e-5f; };

		const auto plain = cs::weather::ResolveDayPhase(calls(current, nullptr, kDay, kEarlySunset, 0.3f, 1.0f), &current, nullptr, {});
		CHECK(plain.Valid() && plain.times[0] == kDay && plain.times[1] == kEarlySunset && near(plain.weights[1], 0.3f) && !plain.ambiguous);
		// Mid-transition the time weights come out of the transition's.
		const auto blended = cs::weather::ResolveDayPhase(calls(current, &last, kDay, kEarlySunset, 0.3f, 0.25f), &current, &last, {});
		CHECK(blended.Valid() && blended.times[0] == kDay && blended.times[1] == kEarlySunset && near(blended.weights[0], 0.7f) && near(blended.weights[1], 0.3f));
		// A full weight on one time: no second time.
		const auto whole = cs::weather::ResolveDayPhase(calls(current, nullptr, kNight, kEarlySunrise, 0.0f, 1.0f), &current, nullptr, {});
		CHECK(whole.Valid() && whole.times[0] == kNight && whole.times[1] == kNoTime && near(whole.weights[0], 1.0f));
		// Colors from elsewhere (a lighting template): no phase; nothing read: no phase.
		auto foreign = calls(current, nullptr, kDay, kEarlySunset, 0.3f, 1.0f);
		foreign[4].colors[0] = 0xABCDEF;
		CHECK(!cs::weather::ResolveDayPhase(foreign, &current, nullptr, {}).Valid());
		CHECK(!cs::weather::ResolveDayPhase({}, &current, nullptr, {}).Valid());

		// Night and early sunrise the same in every type (NAC_DarkSky, NAC_SnowStorm).
		auto same = current;
		for (auto& row : same)
			row[kEarlySunrise] = row[kNight];
		const auto both = cs::weather::ResolveDayPhase(calls(same, nullptr, kNight, kEarlySunrise, 0.4f, 1.0f), &same, nullptr, {});
		CHECK(both.Valid() && both.ambiguous && both.times[0] == kNight && both.times[1] == kEarlySunrise);
		// The unique side anchors the other next to it in the day's order.
		const auto anchored = cs::weather::ResolveDayPhase(calls(same, nullptr, kEarlySunrise, kSunrise, 0.5f, 1.0f), &same, nullptr, {});
		CHECK(anchored.Valid() && anchored.ambiguous && anchored.times[0] == kEarlySunrise && anchored.times[1] == kSunrise);
		// The previous phase wins a tie; a transition from a weather without the tie settles it.
		DayPhase previous;
		previous.times = { kEarlySunrise, kNoTime };
		const auto kept = cs::weather::ResolveDayPhase(calls(same, nullptr, kNight, kNight, 0.0f, 1.0f), &same, nullptr, previous);
		CHECK(kept.Valid() && kept.times[0] == kEarlySunrise);
		const auto settled = cs::weather::ResolveDayPhase(calls(same, &last, kNight, kSunrise, 0.0f, 0.5f), &same, &last, previous);
		CHECK(settled.Valid() && !settled.ambiguous && settled.times[0] == kNight);
		CHECK(cs::weather::TimeName(kEarlySunset) == "early sunset" && cs::weather::TimeName(kNoTime) == "none");
	}

	// [reference] clear in the packs: one key or a list, normalized; the last pack that sets it wins; anything else warns.
	void TestClearReference()
	{
		const std::vector<cs::weather::PackSource> packs{
			{ "A.toml", "[reference]\nclear = \"0x1D670E~Fallout4.esm\"\n" },
			{ "B.toml", "[reference]\nclear = [\"0x9111~NAC.esp\", \"0x001d670e~fallout4.esm\"]\n" },
			{ "C.toml", "[reference]\nclear = 5\nsunny = \"0x1~a.esp\"\n" },
		};
		cs::weather::Catalog catalog;
		catalog.Load(packs);
		// The test packs define no templates, so the fallback's warnings come too; only the reference's count here.
		const auto referenceWarnings = [](const cs::weather::Catalog& a_catalog) {
			return std::ranges::count_if(a_catalog.Warnings(), [](const std::string& a_warning) { return a_warning.find("reference.") != std::string::npos; });
		};
		CHECK(referenceWarnings(catalog) == 2);
		const auto references = catalog.ClearReferences();
		CHECK(references.size() == 2 && references[0] == "0x9111~nac.esp" && references[1] == "0x1d670e~fallout4.esm" && catalog.ClearReferencePack() == "B.toml");
		cs::weather::Catalog none;
		none.Load(std::span(packs).first(1));
		CHECK(none.ClearReferences().size() == 1 && none.ClearReferences()[0] == "0x1d670e~fallout4.esm" && referenceWarnings(none) == 0);
	}

	// The inferrer (W2 step 3, W2.5 step 4): one record per rule, in the rules' order, records as the base game and NAC define
	// them, each against its own game's clear sky, and the catalog taking its template only for a weather no pack lists.
	void TestWeatherInference()
	{
		using cs::weather::Record;
		namespace flags = cs::weather::flags;
		constexpr Record kClear = cs::weather::kBaseClearSky;
		const auto rgb = [](int a_r, int a_g, int a_b) { return static_cast<std::uint32_t>(a_r | a_g << 8 | a_b << 16); };
		// A grey sunlight at a share of the clear sky's.
		const auto sun = [&](float a_ratio) {
			const int v = static_cast<int>(std::lround(a_ratio * cs::weather::analyzer::PackedLuminance(kClear.sunlight) * 255.0f));
			return rgb(v, v, v);
		};
		// Fog reaching half at a distance (power 1).
		const auto withFog = [](Record a_record, float a_half) {
			a_record.fogNear = 0.0f;
			a_record.fogFar = 2.0f * a_half;
			a_record.fogPower = 1.0f;
			return a_record;
		};
		Record blue;
		blue.skyUpper = rgb(86, 132, 190);
		blue.skyLower = rgb(127, 166, 210);
		blue.horizon = rgb(161, 179, 200);
		blue.fogNearColor = rgb(11, 12, 13);
		blue.sunlight = sun(1.0f);
		blue = withFog(blue, 70000.0f);
		blue.flags = flags::kPleasant;
		const auto infer = [&](const Record& a_record) { return cs::weather::Infer(a_record, kClear).templateName; };
		const auto with = [](Record a_record, auto a_change) {
			a_change(a_record);
			return a_record;
		};

		// Clear is no more 2D clouds than the clear sky's.
		CHECK(infer(blue) == "clear");
		CHECK(infer(with(blue, [&](Record& r) { r.cloudAlpha = kClear.cloudAlpha + 0.5f; })) == "clear");
		CHECK(infer(with(blue, [&](Record& r) { r.cloudAlpha = kClear.cloudAlpha + 3.0f; })) == "fair");
		// Many 2D clouds under a full sun; radstorm bits alone do not make a storm (NAC_HalfClear).
		CHECK(infer(with(blue, [&](Record& r) { r.cloudAlpha = kClear.cloudAlpha + 8.0f; r.flags = flags::kCloudy | 0x30; })) == "cloudy");
		CHECK(infer(with(blue, [&](Record& r) { r.sunlight = sun(0.85f); r.cloudAlpha = 4.0f; })) == "cloudy");
		CHECK(infer(with(blue, [&](Record& r) { r.sunlight = sun(0.7f); })) == "very_cloudy");
		// Below half the clear sky's sun the sky is overcast, even painted blue.
		CHECK(infer(with(blue, [&](Record& r) { r.sunlight = sun(0.4f); })) == "overcast");
		Record grey = with(blue, [&](Record& r) { r.skyUpper = rgb(200, 200, 200); r.flags = flags::kCloudy; });
		CHECK(infer(with(grey, [&](Record& r) { r.sunlight = sun(0.8f); })) == "bright_overcast");
		CHECK(infer(with(grey, [&](Record& r) { r.sunlight = sun(0.6f); })) == "very_cloudy");
		CHECK(infer(with(grey, [&](Record& r) { r.sunlight = sun(0.4f); })) == "overcast");
		CHECK(infer(with(grey, [&](Record& r) { r.skyUpper = rgb(60, 60, 60); r.sunlight = sun(0.8f); })) == "dark_overcast");
		// Fog hides the clouds; under a dark sun it is a dark deck.
		CHECK(infer(withFog(grey, 7000.0f)) == "fair");
		CHECK(infer(with(withFog(grey, 7000.0f), [&](Record& r) { r.sunlight = sun(0.3f); })) == "dark_overcast");
		// Fog against the game's own clear sky: half by 10000 units is a fog weather where the clear sky reaches 70000 (NAC),
		// not where it reaches 37000 (the base game).
		CHECK(cs::weather::classify::Visibility(10000.0f, 0.0f) == 1.0f);
		CHECK(infer(withFog(grey, 10000.0f)) == "bright_overcast");
		CHECK(cs::weather::Infer(withFog(grey, 10000.0f), withFog(kClear, 70000.0f)).templateName == "fair");
		// Precipitation; the rainy flag alone.
		CHECK(infer(with(grey, [](Record& r) { r.flags = flags::kRainy | 0xC0; r.precipitation = true; })) == "rain");
		CHECK(infer(with(grey, [](Record& r) { r.flags = flags::kRainy | 0xC0; })) == "rain");
		CHECK(infer(with(grey, [](Record& r) { r.flags = flags::kSnow | 0xC0; r.precipitation = true; })) == "snow");
		// Skies kept as authored: tinted, a radstorm, ash, dust, dense fog. A colored horizon counts under fog only.
		CHECK(infer(with(grey, [&](Record& r) { r.skyUpper = rgb(120, 160, 60); })) == "keep_layers");
		CHECK(infer(with(withFog(grey, 7000.0f), [&](Record& r) { r.horizon = rgb(225, 196, 120); })) == "keep_layers");
		CHECK(infer(with(grey, [&](Record& r) { r.horizon = rgb(225, 196, 120); r.sunlight = sun(0.8f); })) == "bright_overcast");
		CHECK(infer(with(grey, [&](Record& r) { r.flags = flags::kSnow | 0x10; r.sunlight = sun(0.3f); })) == "keep_layers");
		CHECK(infer(with(grey, [](Record& r) { r.flags = 0x40; r.precipitation = true; })) == "keep_layers");
		CHECK(infer(with(grey, [](Record& r) { r.flags = flags::kSnow; })) == "keep_layers");
		CHECK(infer(withFog(grey, 2000.0f)) == "keep_layers");
		// A dense fog with its own particles, or a pleasant one, is not kept.
		CHECK(infer(with(withFog(grey, 2000.0f), [](Record& r) { r.precipitation = true; })) == "fair");
		CHECK(!cs::weather::Infer(withFog(grey, 2000.0f), kClear).reason.empty());

		// The base game's records (Fallout4.esm, DLCCoast.esm) against its clearest skies: flags, precipitation, the day fog's
		// near, far and power, the day sky upper, lower and horizon, near fog and sunlight colors, the 2D clouds' alpha.
		CHECK(infer(kClear) == "clear");
		CHECK(infer({ 0x01, false, 3000.0f, 250000.0f, 0.35f, 0x634026, 0x9D7A5C, 0xA29182, 0xB17C4E, 0xE1E1E1, 5.1f }) == "fair");           // CommonwealthClear
		CHECK(infer({ 0x02, false, 1600.0f, 250000.0f, 0.28f, 0x7F613D, 0xEABD8D, 0xC5BA9F, 0x524437, 0x6B6159, 4.0f }) == "overcast");       // CommonwealthOvercast
		CHECK(infer({ 0x01, false, 1500.0f, 250000.0f, 0.35f, 0x362F2A, 0x5D4C3A, 0x504333, 0x8B7258, 0x5A6062, 2.0f }) == "dark_overcast");  // CommonwealthDarkSkies2
		CHECK(infer({ 0x02, false, 800.0f, 160000.0f, 0.15f, 0x906F51, 0xBAA693, 0xBEAA98, 0x956D4A, 0xA5A5A5, 2.0f }) == "keep_layers");     // CommonwealthMisty
		CHECK(infer({ 0xC4, true, 800.0f, 250000.0f, 0.19f, 0xA39574, 0x6F604A, 0x645740, 0x463D30, 0x625B4E, 2.0f }) == "rain");             // CommonwealthRain
		CHECK(infer({ 0x18, false, 1200.0f, 8500.0f, 0.25f, 0x28504A, 0x203532, 0x1E312E, 0x1B2A28, 0x243A38, 1.0f }) == "keep_layers");      // CommonwealthGSRadstorm
		CHECK(infer({ 0x01, false, 800.0f, 200000.0f, 0.35f, 0x4B3416, 0xBCA377, 0x92B7D9, 0xB65404, 0xC4DAF2, 4.0f }) == "clear");           // CommonwealthSanctuaryClear
		CHECK(infer({ 0x01, false, 1000.0f, 50000.0f, 0.35f, 0x634026, 0x9D7A5C, 0xA29182, 0xB17C4E, 0xFFFFFF, 5.1f }) == "fair");            // DLC03_ClearWeather
		CHECK(infer({ 0x02, false, 356.0f, 7000.0f, 0.5f, 0xA39574, 0x6F604A, 0x645540, 0x6E5E3F, 0xAAA195, 1.9f }) == "keep_layers");        // DLC03_RadMistWeather
		// NAC's records (NAC.esp) against NAC_ClearSky.
		constexpr Record kNacClearSky{ 0x01, false, 1000.0f, 600000.0f, 0.32f, 0xBE8456, 0xD2A67F, 0xC8B3A1, 0x0D0C0B, 0xEBEEF0, 0.0f };
		const auto nac = [&](const Record& a_record) { return cs::weather::Infer(a_record, kNacClearSky).templateName; };
		CHECK(nac(kNacClearSky) == "clear");
		CHECK(nac({ 0x01, false, 1000.0f, 600000.0f, 0.65f, 0x58371F, 0x5F4636, 0x6E5943, 0x0A0908, 0xF9F9F9, 2.5f }) == "fair");             // NAC_Clear
		CHECK(nac({ 0x02, false, 1000.0f, 100000.0f, 0.65f, 0x825636, 0xA99076, 0xA79683, 0x050505, 0xBEC8C9, 4.55f }) == "cloudy");          // NAC_Cloudy
		CHECK(nac({ 0x32, false, 1000.0f, 65000.0f, 0.6f, 0xBE8456, 0xD2A67F, 0xC8B3A1, 0x0D0C0B, 0xEBEEF0, 7.9f }) == "cloudy");              // NAC_HalfClear
		CHECK(nac({ 0x02, false, 1000.0f, 80000.0f, 0.55f, 0xDCC5B1, 0xC8BEB4, 0xA08D7A, 0x000000, 0xC4C7C8, 4.05f }) == "bright_overcast");  // NAC_SunnyOvercast
		CHECK(nac({ 0x02, false, 1000.0f, 600000.0f, 0.28f, 0xFFFCF5, 0xB4B1A9, 0x96908A, 0x050505, 0x6A6966, 4.35f }) == "overcast");        // NAC_Overcast
		CHECK(nac({ 0x02, false, 1000.0f, 600000.0f, 0.15f, 0x906F51, 0x645A50, 0x645447, 0x7B7771, 0xF4F4F4, 2.0f }) == "fair");             // NAC_Mist

		// The catalog: a listed weather keeps the pack's template, an unlisted one takes the inferred one, and an inferred
		// name no pack defines falls back to the flags.
		const std::vector<cs::weather::PackSource> packs{
			{ "Templates.toml", "[templates.fair.description]\nLowCoverage = 0.2\n[templates.rain.description]\nLowCoverage = 1.0\n[templates.cloudy]\n[templates.snow]\n[templates.clear]\n" },
			{ "Mods.toml", "[weathers.\"0x10~Test.esp\"]\ninherit = \"clear\"\n" },
		};
		cs::weather::Catalog catalog;
		catalog.Load(packs);
		const auto listed = catalog.Resolve("0x10~test.esp", flags::kRainy, "rain");
		CHECK(listed.templateName == "clear" && listed.templateOrigin == "Mods.toml" && catalog.Lists("0x10~test.esp"));
		const auto inferred = catalog.Resolve("0x11~test.esp", flags::kPleasant, "rain");
		CHECK(inferred.templateName == "rain" && inferred.templateOrigin == "inferred" && !catalog.Lists("0x11~test.esp"));
		const auto unknown = catalog.Resolve("0x11~test.esp", flags::kRainy, "keep_layers");
		CHECK(unknown.templateName == "rain" && unknown.templateOrigin == "flags");
	}

	void TestWeatherTransition()
	{
		cs::weather::TransitionTracker<int> tracker;
		tracker.Step(1, 0);
		CHECK(tracker.previous == 0);
		tracker.Step(2, 1);
		CHECK(tracker.previous == 1);
		// The engine clears its last weather before the transition ends: the previous one is held.
		tracker.Step(2, 0);
		CHECK(tracker.previous == 1);
		tracker.Step(3, 2);
		CHECK(tracker.previous == 2);
		// An instant change has no previous weather.
		tracker.Step(4, 0);
		CHECK(tracker.previous == 0);
	}

	void TestWeatherClassify()
	{
		namespace classify = cs::weather::classify;
		CHECK(classify::Covered(cs::weather::flags::kPleasant) == 0.0f && classify::Covered(cs::weather::flags::kRainy) == 1.0f);
		// r | g << 8 | b << 16: a sky blue is not tinted, a yellow-green is.
		CHECK(classify::Tint(0x00E0A060u) == 0.0f);
		CHECK(classify::Tint(0x0020C0A0u) == 1.0f);
		CHECK(classify::Tinted(0x00E0A060u, 0x0020C0A0u) == 1.0f);
		CHECK(classify::Saturation(0.5f, 0.5f, 0.5f) == 0.0f && classify::Saturation(1.0f, 0.5f, 0.0f) == 1.0f);
		// The fog's half distance. NAC keeps far at 600000 and sets the density through the power: its fog 0.08 (half by
		// about 100 units), rain 0.19 (15600), clear 0.32 (69000), so its clear air reaches farthest.
		CHECK(classify::FogHalfDistance(0.0f, 20000.0f, 1.0f) == 10000.0f && classify::FogHalfDistance(500.0f, 100.0f, 1.0f) == 500.0f);
		CHECK(classify::FogHalfDistance(0.0f, 600000.0f, 0.08f) < classify::FogHalfDistance(0.0f, 600000.0f, 0.19f) &&
		      classify::FogHalfDistance(0.0f, 600000.0f, 0.19f) < classify::FogHalfDistance(0.0f, 600000.0f, 0.32f));
	}

	// The shipped packs: no warnings, every weather of the table they replaced, and each template's description as the class
	// settings gave the clouds before W1 (the picture must not change).
	void TestShippedWeatherPacks()
	{
		const auto directory = FindPackDirectory();
		CHECK(!directory.empty());
		if (directory.empty())
			return;
		std::vector<cs::weather::PackSource> packs;
		for (const auto& entry : std::filesystem::directory_iterator(directory)) {
			std::ifstream file(entry.path(), std::ios::binary);
			std::stringstream text;
			text << file.rdbuf();
			packs.push_back({ entry.path().filename().string(), text.str() });
		}
		cs::weather::Catalog::SortPacks(packs);
		cs::weather::Catalog catalog;
		catalog.Load(packs);
		for (const auto& warning : catalog.Warnings())
			std::cerr << "pack warning: " << warning << '\n';
		CHECK(catalog.Warnings().empty() && catalog.Packs().size() == 6 && catalog.Review().size() == 13);
		// Every review stop names a weather the packs list.
		for (const auto& stop : catalog.Review())
			CHECK(std::ranges::any_of(catalog.Weathers(), [&](const auto& a_weather) { return a_weather.first == stop.weather; }));
		// 61 climate weathers, and six special ones Fallout4.toml keeps on explicit templates (including PrewarPlayerHouseInteriorWeather 0x0FF98F);
		// 11 templates with fog (W3.3 step 4).
		CHECK(catalog.TemplateNames().size() == 11 && catalog.Weathers().size() == 67);

		using Block = cs::weather::Block<std::remove_cv_t<decltype(cs::weather::kDescriptionSchema)>>;
		Block description{ "description", cs::weather::kDescriptionSchema, cs::weather::kDescriptionVariables };
		std::string error;
		CHECK(description.Configure(nullptr, error));
		using cs::weather::LowGenus;
		struct Expected
		{
			const char* name;
			LowGenus low;
			// The old classes' clouds: coverage, type, altocumulus, cirrus, base, thickness, density, keepLayers.
			std::array<float, 8> values;
		};
		constexpr Expected kExpected[]{
			{ "clear", LowGenus::kCumulus, { 0.08f, 0.95f, 0.0f, 0.35f, 1.6f, 1.6f, 200.0f, 0.0f } },
			// Fair: NWS "mostly clear" amounts since W3 review item 19 (the old class had 0.22 and 0.25).
			{ "fair", LowGenus::kCumulus, { 0.15f, 0.9f, 0.05f, 0.4f, 1.5f, 2.2f, 200.0f, 0.0f } },
			{ "cloudy", LowGenus::kCumulus, { 0.42f, 0.8f, 0.45f, 0.4f, 1.4f, 2.6f, 200.0f, 0.0f } },
			{ "very_cloudy", LowGenus::kStratocumulus, { 0.8f, 0.45f, 0.5f, 0.2f, 1.3f, 2.6f, 120.0f, 0.0f } },
			{ "bright_overcast", LowGenus::kStratocumulus, { 0.92f, 0.4f, 0.3f, 0.0f, 1.2f, 2.0f, 170.0f, 0.0f } },
			{ "overcast", LowGenus::kStratocumulus, { 0.95f, 0.3f, 0.2f, 0.0f, 1.0f, 2.0f, 220.0f, 0.0f } },
			{ "dark_overcast", LowGenus::kStratus, { 1.0f, 0.2f, 0.0f, 0.0f, 0.9f, 2.4f, 300.0f, 0.0f } },
			{ "rain", LowGenus::kNimbostratus, { 1.0f, 0.15f, 0.0f, 0.0f, 0.7f, 2.6f, 260.0f, 0.0f } },
			{ "snow", LowGenus::kNimbostratus, { 1.0f, 0.15f, 0.0f, 0.0f, 0.8f, 2.0f, 220.0f, 0.0f } },
			// The old fallback for the 2D-layer class: the overcast deck without high layers, suppressed.
			{ "keep_layers", LowGenus::kStratocumulus, { 0.95f, 0.3f, 0.0f, 0.0f, 1.0f, 2.0f, 220.0f, 1.0f } },
		};
		for (const auto& expected : kExpected) {
			const auto name = std::string("@") + expected.name;
			const auto v = description.Layer(cs::weather::Description{}, catalog.ResolveTemplate(expected.name), name, catalog.Generation());
			const auto genera = cs::weather::UpperGeneraOf(v);
			const std::array<float, 8> got{ v.lowCoverage, v.lowForm, genera.share[static_cast<std::size_t>(cs::weather::UpperGenus::kAltocumulus)],
				genera.share[static_cast<std::size_t>(cs::weather::UpperGenus::kCirrus)], v.lowBase, v.lowThickness, v.lowDensity, v.authoredSky };
			if (got != expected.values)
				std::cerr << "template " << expected.name << " differs from the class it replaced\n";
			CHECK(got == expected.values);
			// Every template keeps the W2 photo layers' genera, so they fade through a transition.
			CHECK(v.lowGenus == expected.low && v.middleGenus == cs::weather::MiddleGenus::kAltocumulus && v.highGenus == cs::weather::HighGenus::kCirrus);
		}
		CHECK(description.Warnings().empty());
		// Validate all 4 registered blocks (block names, variable names, types, ranges) eagerly against the shipped packs.
		constexpr std::array<std::string_view, 4> kShippedBlocks{ "description", "atmosphere", "postprocessing", "ibl" };
		CHECK(catalog.ValidateBlockNames(kShippedBlocks).empty());
		CHECK(description.ValidatePacks(catalog).empty());
		cs::weather::Block atmosphere{ "atmosphere", cs::features::atmosphere::kSchema, cs::features::atmosphere::kWeatherVariables };
		cs::weather::Block postProcessing{ "postprocessing", cs::features::post_processing::kSchema, cs::features::post_processing::kWeatherVariables };
		cs::weather::Block ibl{ "ibl", cs::features::image_based_lighting::kSchema, cs::features::image_based_lighting::kWeatherVariables };
		CHECK(atmosphere.ValidatePacks(catalog).empty());
		CHECK(postProcessing.ValidatePacks(catalog).empty());
		CHECK(ibl.ValidatePacks(catalog).empty());

		const std::pair<const char*, const char*> kSpots[]{
			{ "0x1d670e~fallout4.esm", "clear" }, { "0x9111~nac.esp", "cloudy" }, { "0x40cd2~nac.esp", "very_cloudy" },
			{ "0x40cb7~nac.esp", "keep_layers" }, { "0x74fa~dlccoast.esm", "rain" }, { "0x30ace~dlcnukaworld.esm", "keep_layers" }
		};
		for (const auto& [key, name] : kSpots)
			CHECK(catalog.Resolve(key, 0).templateName == name);
		// Weathers no pack lists fall back by their flags as before: rain, snow, cloudy, else fair.
		CHECK(catalog.FallbackTemplate(cs::weather::flags::kRainy | cs::weather::flags::kCloudy) == "rain");
		CHECK(catalog.FallbackTemplate(cs::weather::flags::kSnow) == "snow");
		CHECK(catalog.FallbackTemplate(cs::weather::flags::kCloudy) == "cloudy");
		CHECK(catalog.FallbackTemplate(cs::weather::flags::kPleasant) == "fair");

		// The base game alone (W2.5 step 3): NAC.toml is not used, and the base game's pack names the templates, the
		// clear-sky reference's clear among them. The review stops keep their numbers.
		cs::weather::Catalog vanilla;
		vanilla.Load(packs, LoadOrder({ "Fallout4.esm", "DLCCoast.esm", "DLCNukaWorld.esm" }));
		CHECK(vanilla.Warnings().empty() && vanilla.Packs().size() == 5 && vanilla.Skipped().size() == 1 && vanilla.Skipped()[0].name == "NAC.toml");
		CHECK(vanilla.Review().size() == 13 && vanilla.Resolve("0x1d670e~fallout4.esm", 0).templateName == "clear");
		const auto baseOvercast = vanilla.Resolve("0x1c8556~fallout4.esm", 0);
		CHECK(baseOvercast.templateName == "overcast" && baseOvercast.templateOrigin == "Fallout4.toml");
		// With NAC: its pack applies last and puts NAC's overcast on overcast.
		cs::weather::Catalog nac;
		nac.Load(packs, LoadOrder({ "Fallout4.esm", "DLCCoast.esm", "DLCNukaWorld.esm", "NAC.esp" }));
		CHECK(nac.Packs().size() == 6 && nac.Packs().back() == "NAC.toml" && nac.Skipped().empty());
		const auto overcast = nac.Resolve("0x1c8556~fallout4.esm", 0);
		CHECK(overcast.templateName == "overcast" && overcast.templateOrigin == "NAC.toml");
	}

	// Eager pack validation (C1), flat scalar arrays & Float3 interpolation, safety range guards & clamping warnings (C6),
	// and dead-variable removal verification (M2).
	void TestWeatherPackValidationAndArrays()
	{
		namespace atmo = cs::features::atmosphere;
		namespace pp = cs::features::post_processing;
		// Verify Atmosphere removed dead SunGlare (25 variables with W6.1 storm dynamics) and PostProcessing exposes 14 variables.
		CHECK(atmo::kWeatherVariables.size() == 25);
		CHECK(std::ranges::find(atmo::kWeatherVariables, "SunGlare") == atmo::kWeatherVariables.end());
		CHECK(pp::kWeatherVariables.size() == 14);

		const std::vector<cs::weather::PackSource> packs{ {
			"Test.toml",
			R"(
[templates.good.postprocessing]
ShadowsGain = [0.8, 1.0, 1.2]
MidtonesGain = [1, 2, 1]
Temperature = 70.0
BloomIntensity = 0.08

[templates.target.postprocessing]
ShadowsGain = [1.2, 1.0, 0.8]

[templates.bad.Atmosphere]
Haze = 1.5

[templates.bad.ImageBasedLighting]
SkyIBLScale = 1.0

[templates.bad.postprocessing]
Temperature = 6500.0
ShadowsGain = [-0.5, 1.0, 10.0]
HighlightsGain = [1.0, 1.0]
UnknownField = 1.0
NestedArray = [[1.0]]
)"
		} };
		cs::weather::Catalog catalog;
		catalog.Load(packs);
		// Catalog rejects nested arrays while accepting flat scalar arrays.
		CHECK(std::ranges::any_of(catalog.Warnings(), [](const std::string& w) { return w.find("NestedArray") != std::string::npos; }));

		// ValidateBlockNames catches wrong casing ("Atmosphere") and unknown names ("ImageBasedLighting").
		constexpr std::array<std::string_view, 4> kKnown{ "description", "atmosphere", "postprocessing", "ibl" };
		const auto nameWarnings = catalog.ValidateBlockNames(kKnown);
		CHECK(nameWarnings.size() == 2);
		CHECK(std::ranges::any_of(nameWarnings, [](const std::string& w) { return w.find("use 'atmosphere'") != std::string::npos; }));
		CHECK(std::ranges::any_of(nameWarnings, [](const std::string& w) { return w.find("ImageBasedLighting") != std::string::npos && w.find("unknown block") != std::string::npos; }));

		// Eager Block::ValidatePacks catches unknown variable, bad Float3 length, and out-of-range clamping.
		cs::weather::Block ppBlock{ "postprocessing", pp::kSchema, pp::kWeatherVariables };
		const auto ppWarnings = ppBlock.ValidatePacks(catalog);
		CHECK(std::ranges::any_of(ppWarnings, [](const std::string& w) { return w.find("UnknownField") != std::string::npos; }));
		CHECK(std::ranges::any_of(ppWarnings, [](const std::string& w) { return w.find("HighlightsGain") != std::string::npos; }));
		CHECK(std::ranges::any_of(ppWarnings, [](const std::string& w) { return w.find("Temperature") != std::string::npos && w.find("clamped") != std::string::npos; }));
		CHECK(std::ranges::any_of(ppWarnings, [](const std::string& w) { return w.find("ShadowsGain[0]") != std::string::npos && w.find("clamped") != std::string::npos; }));
		CHECK(std::ranges::any_of(ppWarnings, [](const std::string& w) { return w.find("ShadowsGain[2]") != std::string::npos && w.find("clamped") != std::string::npos; }));

		// Clamped bad values stay within safe LUT bounds (no NaN / FP16 overflow).
		const auto badResolved = catalog.ResolveTemplate("bad");
		const auto clamped = ppBlock.Layer(pp::Settings{}, badResolved, "@bad", catalog.Generation());
		CHECK(clamped.temperature == 200.0f);
		CHECK(clamped.shadowsGain[0] == 0.05f && clamped.shadowsGain[1] == 1.0f && clamped.shadowsGain[2] == 4.0f);

		// Valid Float3 arrays (both float and integer elements) parse and interpolate smoothly component-wise.
		const auto goodResolved = catalog.ResolveTemplate("good");
		const auto targetResolved = catalog.ResolveTemplate("target");
		const auto goodVals = ppBlock.Layer(pp::Settings{}, goodResolved, "@good", catalog.Generation());
		CHECK(goodVals.shadowsGain[0] == 0.8f && goodVals.shadowsGain[1] == 1.0f && goodVals.shadowsGain[2] == 1.2f);
		CHECK(goodVals.midtonesGain[0] == 1.0f && goodVals.midtonesGain[1] == 2.0f && goodVals.midtonesGain[2] == 1.0f);
		const auto mid = ppBlock.Evaluate(pp::Settings{}, &goodResolved, "@good", &targetResolved, "@target", 0.5f, catalog.Generation());
		CHECK(std::abs(mid.shadowsGain[0] - 1.0f) < 1e-5f && std::abs(mid.shadowsGain[1] - 1.0f) < 1e-5f && std::abs(mid.shadowsGain[2] - 1.0f) < 1e-5f);

		// CW-0: Spectral aerosol/cloud/lightning Description extensions + zero-script [continuity] Markov & diurnal engine.
		{
		const std::vector<cs::weather::PackSource> cw0Packs{ {
			"CW0Test.toml",
			R"(
[templates.clear]
stage = "clear"
[templates.clear.description]
LowCoverage = 0.08

[templates.fair]
stage = "fair"

[templates.cloudy]
stage = "cloudy"

[templates.rain]
stage = "rain"

[templates.snow]
stage = "snow"

[templates.radstorm3d]
stage = "radstorm"
[templates.radstorm3d.description]
AuthoredSky = 0.0
LowCoverage = 0.96
AerosolTint = [0.62, 1.22, 0.54]
CloudTint = [0.72, 1.12, 0.64]
LightningColor = [0.48, 1.00, 0.56]

[weathers."0x1D670E~Fallout4.esm"]
inherit = "clear"

[weathers."0x1C3D5E~Fallout4.esm"]
inherit = "radstorm3d"

[continuity]
default_affinity = 0.15
diurnal_strength = 1.0
min_hold_hours = 1.25

[continuity.transitions.clear]
clear = 1.2
fair = 2.0
mist = 1.4
storm = 0.02

[continuity.transitions.storm]
rain = 2.5
sunshower = 2.4
clear = 0.02

[[continuity.diurnal]]
stage = "mist"
start = 4.5
end = 8.5
weight = 3.0

[[continuity.diurnal]]
stage = "fog"
start = 22.0
end = 6.5
weight = 2.5
)"
		} };

		cs::weather::Catalog cw0Catalog;
		cw0Catalog.Load(cw0Packs);
		CHECK(cw0Catalog.Warnings().empty());
		CHECK(cw0Catalog.Continuity().active);
		CHECK(std::abs(cw0Catalog.Continuity().defaultAffinity - 0.15f) < 1e-5f);
		CHECK(cw0Catalog.StageOf("0x1d670e~fallout4.esm", "clear") == "clear");
		CHECK(cw0Catalog.StageOf("0x1c3d5e~fallout4.esm", "radstorm3d") == "radstorm");

		// Description parses and smoothly interpolates AerosolTint / CloudTint / LightningColor with 0 warnings.
		cs::weather::Block descBlock{ "description", cs::weather::kDescriptionSchema, cs::weather::kDescriptionVariables };
		CHECK(descBlock.ValidatePacks(cw0Catalog).empty());
		const auto clearRes = cw0Catalog.Resolve("0x1d670e~fallout4.esm", cs::weather::flags::kPleasant);
		const auto radRes = cw0Catalog.Resolve("0x1c3d5e~fallout4.esm", cs::weather::flags::kCloudy);
		const auto clearDesc = descBlock.Layer(cs::weather::Description{}, clearRes, "0x1d670e~fallout4.esm", cw0Catalog.Generation());
		const auto radDesc = descBlock.Layer(cs::weather::Description{}, radRes, "0x1c3d5e~fallout4.esm", cw0Catalog.Generation());
		CHECK(clearDesc.aerosolTint[0] == 1.0f && clearDesc.aerosolTint[1] == 1.0f && clearDesc.aerosolTint[2] == 1.0f);
		CHECK(std::abs(radDesc.aerosolTint[1] - 1.22f) < 1e-5f && std::abs(radDesc.cloudTint[0] - 0.72f) < 1e-5f);
		CHECK(std::abs(radDesc.lightningColor[1] - 1.00f) < 1e-5f && std::abs(radDesc.lightningColor[0] - 0.48f) < 1e-5f);
		const auto midDesc = descBlock.Evaluate(cs::weather::Description{}, &clearRes, "0x1d670e~fallout4.esm", &radRes, "0x1c3d5e~fallout4.esm", 0.5f, cw0Catalog.Generation());
		CHECK(std::abs(midDesc.aerosolTint[1] - 1.11f) < 1e-4f);
		CHECK(std::abs(midDesc.lightningColor[0] - 0.63f) < 1e-4f);

		// Simulation carries per-weather lightningColor into DynamicState on strike onset.
		cs::weather::Simulation sim;
		cs::weather::SimulationInput in{};
		in.realDeltaSec = 0.016f;
		in.cloudCoverage = 0.95f;
		in.lightningColor[0] = radDesc.lightningColor[0];
		in.lightningColor[1] = radDesc.lightningColor[1];
		in.lightningColor[2] = radDesc.lightningColor[2];
		sim.TriggerLightning(0.0f, 1.5f, 0.5f, 1.0f, 0.8f, false, cs::weather::lightning::BoltKind::kCloudToGround, 42u);
		const auto dyn = sim.Step(in);
		CHECK(dyn.lightningActive);
		CHECK(std::abs(dyn.lightningColor[0] - 0.48f) < 1e-5f && std::abs(dyn.lightningColor[1] - 1.00f) < 1e-5f);

		// Diurnal curves: dawn mist peaks at 06:00 and drops to 1.0 at 14:00; midnight-wrapping fog peaks at 01:00 and 23:00.
		const float mistDawn = cs::weather::continuity::EvaluateDiurnal(cw0Catalog.Continuity(), "mist", 6.0f);
		const float mistNoon = cs::weather::continuity::EvaluateDiurnal(cw0Catalog.Continuity(), "mist", 14.0f);
		const float fogNight = cs::weather::continuity::EvaluateDiurnal(cw0Catalog.Continuity(), "fog", 1.0f);
		const float fogLate = cs::weather::continuity::EvaluateDiurnal(cw0Catalog.Continuity(), "fog", 23.0f);
		const float fogMidday = cs::weather::continuity::EvaluateDiurnal(cw0Catalog.Continuity(), "fog", 13.0f);
		CHECK(std::abs(mistDawn - 3.0f) < 1e-4f && std::abs(mistNoon - 1.0f) < 1e-4f);
		CHECK(std::abs(fogNight - 2.5f) < 1e-4f && std::abs(fogLate - 2.5f) < 1e-4f && std::abs(fogMidday - 1.0f) < 1e-4f);

		// 10,000-draw Monte Carlo continuity check: clear -> storm suppressed (< 1%), dawn mist boosted vs afternoon.
		const std::array<cs::weather::ContinuityCandidate, 4> pool{ {
			{ "clear", "clear", 30.0f },
			{ "fair", "fair", 30.0f },
			{ "mist", "mist", 15.0f },
			{ "storm", "storm", 25.0f },
		} };
		std::size_t stormCount = 0, mistDawnCount = 0, mistNoonCount = 0;
		for (int i = 0; i < 10000; ++i) {
			const float u = (static_cast<float>(i) + 0.5f) / 10000.0f;
			const auto idxDawn = cs::weather::continuity::ChooseNextIndex(cw0Catalog.Continuity(), "clear", 6.0f, pool, u);
			const auto idxNoon = cs::weather::continuity::ChooseNextIndex(cw0Catalog.Continuity(), "clear", 14.0f, pool, u);
			CHECK(idxDawn.has_value() && idxNoon.has_value());
			if (*idxNoon == 3u)
				++stormCount;
			if (*idxDawn == 2u)
				++mistDawnCount;
			if (*idxNoon == 2u)
				++mistNoonCount;
		}
		CHECK(stormCount < 100u);  // < 1% direct clear->storm jump vs 25% uniform
		CHECK(mistDawnCount > mistNoonCount * 2u);
		}
	}
}
