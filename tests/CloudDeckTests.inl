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

		// The UDS single-layer volumetric clouds' deck share and optical depth (measured on UDS .uvol assets):
		// overcast (0.95, erosion 1.2, 220 per km, 1 to 3 km) conserves vertical tau independent of LowThickness,
		// scales with CloudErosion, and keeps meanDensity * extinction * (top - bottom) == opticalDepth.
		CHECK(deck::DeckShare(0.6f) == 0.0f && deck::DeckShare(0.9f) == 1.0f && near(deck::DeckShare(0.75f), 0.5f, 1e-6f));
		const auto overcast = deck::LowDeck(0.95f, 1.2f, 220.0f, 1.0f, 3.0f);
		CHECK(overcast.share == 1.0f && near(overcast.top, 1.0f + 0.46f * 2.0f, 1e-5f));
		CHECK(near(overcast.layer.opticalDepth, 17.91f * 1.1f, 0.01f));
		CHECK(near(overcast.meanDensity * 220.0f * (overcast.top - overcast.bottom), overcast.layer.opticalDepth, 1e-4f));
		// Thickness conservation: changing LowThickness preserves vertical tau while adjusting meanDensity.
		const auto thick = deck::LowDeck(0.95f, 1.2f, 220.0f, 1.0f, 7.0f);
		CHECK(near(thick.layer.opticalDepth, overcast.layer.opticalDepth, 1e-5f) && thick.meanDensity < overcast.meanDensity);
		// Erosion response: smoother stratus (lower CloudErosion) thickens vertical tau, cumulus erosion thins it.
		const auto smooth = deck::LowDeck(0.95f, 0.4f, 220.0f, 1.0f, 3.0f);
		const auto billow = deck::LowDeck(0.95f, 1.8f, 220.0f, 1.0f, 3.0f);
		CHECK(smooth.layer.opticalDepth > overcast.layer.opticalDepth && billow.layer.opticalDepth < overcast.layer.opticalDepth);
		// Partial deck (0.6 < coverage <= 0.75): no zero-tau dead zone while share > 0.
		const auto broken = deck::LowDeck(0.7f, 1.2f, 120.0f, 1.3f, 3.9f);
		CHECK(broken.share > 0.0f && broken.share < 0.5f && broken.layer.opticalDepth > 0.0f && broken.meanDensity > 0.0f);
		// Below deck threshold: share, density and tau are all 0.
		const auto clear = deck::LowDeck(0.5f, 1.2f, 200.0f, 1.4f, 4.0f);
		CHECK(clear.share == 0.0f && clear.meanDensity == 0.0f && clear.layer.opticalDepth == 0.0f);
	}
}
