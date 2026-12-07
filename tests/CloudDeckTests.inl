// Cloud decks (features/Atmosphere/src/CloudDeck.h, weather framework W3.2): the delta-Eddington passage of a deck and
// the CIE overcast base. Included from FeatureConfigTests.cpp.

#include "CloudDeck.h"

namespace
{
	void TestCloudDeck()
	{
		namespace deck = cs::features::atmosphere::deck;
		const auto near = [](float a_value, float a_expected, float a_tolerance) { return std::abs(a_value - a_expected) <= a_tolerance; };

		// No cloud passes everything.
		const deck::Layer none{};
		CHECK(deck::Transmittance(none, 1.0f) == 1.0f && deck::Transmittance(none, 0.2f) == 1.0f);
		CHECK(deck::DirectTransmittance(none, 0.5f) == 1.0f && deck::DiffuseTransmittance(none, 0.5f) == 0.0f);
		CHECK(deck::SkyTransmittance(none) == 1.0f && deck::SkyReflectance(none) == 0.0f && deck::Interreflection(none, 0.8f) == 1.0f);

		// Values of the closed form (g 0.85), which a Monte Carlo slab matched within 0.01 overhead and 0.02 at mu0 0.5
		// (2026-12-05, SkinTests/refs/w3_design.md section 8).
		const deck::Layer ten{ 10.0f };
		const deck::Layer twenty{ 20.0f };
		CHECK(near(deck::Transmittance(ten, 1.0f), 0.581f, 0.002f) && near(deck::Transmittance(ten, 0.5f), 0.412f, 0.002f));
		CHECK(near(deck::Transmittance(twenty, 1.0f), 0.384f, 0.002f) && near(deck::SkyTransmittance(twenty), 0.308f, 0.002f));
		CHECK(near(deck::Transmittance(deck::Layer{ 53.0f }, 1.0f), 0.180f, 0.002f));

		// The air over the deck (W3.7): no air reflects nothing; Rayleigh's blue reflects most; without air
		// the sky over the deck is the clear sky's, and a top as reflective as the ground (the beam at mu0 = 2/3, where it
		// passes as the sky's light) gives the clear sky's too; a brighter top, more light.
		CHECK(deck::AirReflectance(0.0f, 0.0f, 0.8f) == 0.0f);
		CHECK(deck::AirReflectance(0.21f, 0.0f, 0.8f) > deck::AirReflectance(0.05f, 0.0f, 0.8f));
		CHECK(near(deck::AirReflectance(0.0f, 0.2f, 0.8f), deck::AirReflectance(0.04f, 0.0f, 0.8f), 1e-6f));
		CHECK(deck::SkyOverDeck(0.3f, 1.0f, 0.7f, 0.7f, 0.3f, 0.0f, 0.0f) == 0.3f);
		{
			const deck::Layer layer{ 20.0f };
			const float r = deck::SkyReflectance(layer);
			const float beamUp = 1.0f - deck::Transmittance(layer, 2.0f / 3.0f);
			CHECK(near(deck::SkyOverDeck(0.3f, 1.0f, beamUp, r, r, 0.1f, 0.1f), 0.3f, 1e-5f));
			CHECK(deck::SkyOverDeck(0.3f, 1.0f, beamUp, r, 0.3f, 0.1f, 0.1f) > 0.3f);
		}

		// The sky's diffuse light is the beam's at mu0 = 2/3, where the exponential term vanishes.
		for (const float tau : { 0.5f, 3.0f, 30.0f, 300.0f }) {
			const deck::Layer layer{ tau };
			CHECK(near(deck::Transmittance(layer, 2.0f / 3.0f), deck::SkyTransmittance(layer), 1e-5f));
			CHECK(near(deck::SkyTransmittance(layer) + deck::SkyReflectance(layer), 1.0f, 1e-6f));
		}

		// Thicker passes less, a higher sun more; the unscattered beam is a part of all that passes.
		float last = 1.0f;
		for (const float tau : { 1.0f, 5.0f, 20.0f, 80.0f, 400.0f }) {
			const deck::Layer layer{ tau };
			const float overhead = deck::Transmittance(layer, 1.0f);
			CHECK(overhead < last && deck::Transmittance(layer, 0.3f) < overhead);
			for (const float mu : { 0.05f, 0.3f, 1.0f }) {
				const auto pass = deck::Pass(layer, mu);
				CHECK(pass.direct >= 0.0f && pass.diffuse >= 0.0f && pass.direct + pass.diffuse <= 1.0f + 1e-6f);
				CHECK(near(pass.direct + pass.diffuse, deck::Transmittance(layer, mu), 1e-6f));
			}
			last = overhead;
		}
		CHECK(deck::Transmittance(deck::Layer{ 1e5f }, 1.0f) < 1e-3f);
		// The forward peak with the beam (W3.6): more beam, less diffuse, the same total, never more than it.
		for (const float tau : { 0.5f, 2.0f, 10.0f }) {
			for (const float mu : { 1.0f, 0.5f, 0.15f }) {
				const deck::Layer plain{ tau }, peak{ tau, deck::kDropletG, deck::kDropletPeakFree };
				const auto a = deck::Pass(plain, mu), b = deck::Pass(peak, mu);
				CHECK(b.direct >= a.direct && b.diffuse <= a.diffuse && b.direct <= deck::Transmittance(peak, mu));
				CHECK(near(a.direct + a.diffuse, b.direct + b.diffuse, 1e-6f));
				CHECK(near(b.direct, std::exp(-deck::kDropletPeakFree * tau / mu), 1e-6f));
			}
		}
		const deck::Layer thin{ 2.0f }, thinPeak{ 2.0f, deck::kDropletG, deck::kDropletPeakFree };
		CHECK(deck::Pass(thinPeak, 0.5f).direct > deck::Pass(thin, 0.5f).direct && deck::Pass(thinPeak, 0.5f).diffuse < deck::Pass(thin, 0.5f).diffuse);
		const auto below = deck::Pass(ten, -0.1f);
		CHECK(below.direct == 0.0f && below.diffuse == 0.0f);

		// Snow under a deck: the ground and the base reflect the light between them, 1 / (1 - A R).
		CHECK(near(deck::Interreflection(twenty, 0.8f), 1.0f / (1.0f - 0.8f * (1.0f - 0.30769f)), 1e-3f));
		CHECK(deck::Interreflection(twenty, 0.0f) == 1.0f);

		// The CIE overcast base: its level irradiance is the one it was given, its horizon a third of its zenith.
		double irradiance = 0.0;
		for (int i = 0; i < 2000; ++i) {
			const double cosTheta = (i + 0.5) / 2000.0;
			irradiance += 2.0 * 3.14159265358979 * deck::OvercastRadiance(static_cast<float>(cosTheta)) * cosTheta / 2000.0;
		}
		CHECK(near(static_cast<float>(irradiance), 1.0f, 1e-3f));
		CHECK(near(deck::OvercastRadiance(1.0f) / deck::OvercastRadiance(0.0f), 3.0f, 1e-5f));

		// The volumetric clouds' deck share and the overcast template's deck (stratocumulus 0.95, type 0.3, 220 per km,
		// 1 to 3 km): closed, a quarter of the density, its top at 0.78 * 0.8 of the layer.
		CHECK(deck::DeckShare(0.6f) == 0.0f && deck::DeckShare(0.9f) == 1.0f && near(deck::DeckShare(0.75f), 0.5f, 1e-6f));
		const auto overcast = deck::LowDeck(0.95f, 0.3f, 220.0f, 1.0f, 3.0f);
		CHECK(overcast.share == 1.0f && overcast.meanDensity == 0.25f && near(overcast.top, 1.0f + 0.78f * 0.8f * 2.0f, 1e-5f));
		CHECK(near(overcast.layer.opticalDepth, 68.64f, 0.01f));
		// A breaking deck thins: it closes past half its share.
		const auto broken = deck::LowDeck(0.7f, 0.5f, 120.0f, 1.3f, 3.9f);
		CHECK(broken.share > 0.0f && broken.share < 0.5f && broken.meanDensity == 0.0f && broken.layer.opticalDepth == 0.0f);
		// W4.3: made of elements, the overcast deck's column is shorter by the seams' reliefs times their mean share and its
		// density falls toward the seams'; a stratus sheet's (type below 0.05) is not.
		const auto elements = deck::LowDeck(0.95f, 0.3f, 220.0f, 1.0f, 3.0f, true);
		const float seams = deck::ElementStrength(0.3f) * (1.0f - deck::kMeanElements);
		CHECK(seams > 0.0f && near(elements.top - elements.bottom, (overcast.top - overcast.bottom) - (deck::kElementTopRelief + deck::kElementBaseRelief) * seams, 1e-4f));
		CHECK(near(elements.meanDensity, 0.25f * (1.0f - seams * (1.0f - deck::kSeamDensity)), 1e-6f));
		CHECK(deck::LowDeck(1.0f, 0.0f, 300.0f, 0.9f, 3.3f, true).layer.opticalDepth == deck::LowDeck(1.0f, 0.0f, 300.0f, 0.9f, 3.3f).layer.opticalDepth);
		// W4.4: moderate rain (4 mm an hour) on the rain template's deck (0.7 to 3.3 km): the deck stays at its base, which
		// fades in over 0.3 km (half of it counted); the fragments hang 0.4 km below it; no precipitation changes nothing.
		const auto dry = deck::LowDeck(1.0f, 0.15f, 260.0f, 0.7f, 3.3f);
		const auto wet = deck::LowDeck(1.0f, 0.15f, 260.0f, 0.7f, 3.3f, false, 4.0f);
		const auto shape = deck::PrecipitationBase(4.0f);
		CHECK(shape.ramp == 0.3f && shape.band == 0.4f && shape.fragments == 0.3f && deck::PrecipitationBase(0.0f).band == 0.0f);
		CHECK(near(wet.bottom, 0.7f + 0.5f * (0.3f - 0.05f * 2.6f), 1e-5f) && wet.layer.opticalDepth < dry.layer.opticalDepth);
		CHECK(deck::LowDeck(1.0f, 0.15f, 260.0f, 0.7f, 3.3f, false, 0.0f).layer.opticalDepth == dry.layer.opticalDepth);
	}
}
