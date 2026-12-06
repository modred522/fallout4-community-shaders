#pragma once

#include "Settings/SettingsSchema.h"

#include <array>
#include <cstdint>
#include <string_view>

namespace cs::features::atmosphere
{
	// The aerosol as the weather's description gives it (W3.3 step 5, ModelFog): single-scattering albedo, asymmetry and
	// Angstrom exponent, for the sky's Mie scattering (the scattering at 550 nm stays the medium's) and the world's haze.
	struct Aerosol
	{
		float albedo = 0.9f;
		float asymmetry = 0.8f;
		float angstrom = 0.0f;
	};

	struct Settings
	{
		// Sky.
		float skyBrightness = 1.0f;
		// 0 draws the physical sky, 1 the weather's authored sky colors.
		float authoredBlend = 0.0f;
		// Covered weathers (cloudy, rainy, snowy, foggy) and grey skies take this share of their authored sky, until
		// volumetric clouds can light an overcast sky; a clear-sky model alone shows dark gaps between overcast cloud
		// layers. Tinted skies (radiation storms) and interiors keep all of theirs (W2 authority switch 1 is this at 0).
		float weatherSkyBlend = 1.0f;
		// The authored sky that share keeps gives only its brightness; its colour is the hue of the light a cloud deck
		// passes on (W2.5 step 5). Off again since the W2.5 audit: it took the cloudy flag for a deck, so cumulus weathers
		// lost the blue between their clouds, and it retints authored data instead of lighting a deck. W3's cloud decks
		// replace this and WeatherSkyBlend together.
		bool coveredSkyGrey = false;
		// The overcast sky from the cloud deck (weather framework W3.2): covered weathers' sky, haze and cloud bases are lit
		// by the deck the description's low layer forms (CloudDeck.h) instead of taking their authored sky; only the weathers
		// that keep their layers keep theirs, and so does their fog; the other weathers' fog is lit by the model (the sun
		// and moon through the deck, the light under it). Off until reviewed.
		bool cloudDeckSky = false;
		// The air over the cloud deck sends part of what its bright top reflects back down onto it (weather framework W3.7;
		// CloudDeck.h SkyOverDeck). Off until reviewed.
		bool cloudDeckAirLight = false;
		// The fog from the model (weather framework W3.3; SkinTests/refs/w3_design.md section 9), outdoors: so far its sky
		// light, the sky's to first order weighted by the fog's phase function (FO4/Atmosphere/Deck.hlsli SkyLight), instead of
		// the game's ambient (FogGameAmbient, for the clouds too) and the drawn sky along the view (SkyMatchedHaze); and the
		// air's extinction from the description's visibility, which the record level then reads from the fog curve's
		// extinction (World/Weather/FogFit.h) instead of its half distance, one knob for the sky's haze and the world's; and
		// the rest of the fog's shape from the description too (its near veil and where it starts, greatest opacity and haze top, which the
		// record level reads from the fog curve), so the renderer no longer reads the record's fog; and a fog layer of water
		// droplets (the description's FogLayerExtinction and FogLayerDepth, from the fog template) lit under the droplets
		// above each point as under the cloud deck (FO4/Atmosphere/FogModel.hlsli), which replaces the fog weathers' cloud
		// suppression (classify::Foggy). Off until reviewed.
		bool modelFog = false;
		// The weather does not dim the sky's sun (W2 authority switch 2, off since the W2 review): the weather's grey factor
		// on the climate's sun (Atmosphere::ReadFixedSun, the only calibration since W3.1) is 1. Covered skies turn 9-16
		// levels brighter until W3's cloud decks take the light away.
		bool sunFromClearSky = false;
		// How far the ground's sunlight moves to the hue of this model's sun at the camera, its brightness the weather's (W2
		// 七.2 item 3b, 0 since the W2 and W2.5 reviews; upstream Physical Sky lights the ground with its sun outright).
		// Sky Sync applies it; a share rather than a switch, so a weather's override blends through a transition.
		float groundSunTint = 0.0f;
		// How far the ground's sun is the clear sky's through the clouds overhead (W2 七.2 item 3c, 0 since the W2 review):
		// Cloud Shadows' opacity from the clouds' own field around the camera (full for broken clouds, none for an even
		// cover), the light raised so its mean under that shadow stays the weather's, never above the clear sky's sun (nor
		// dimmed); the fog takes the same light. A share, as GroundSunTint.
		float cloudLitSun = 0.0f;
		// The ground's sun from this model (weather framework W3.4 step 1): the sky's own sun at the camera through the
		// atmosphere, set outright by Sky Sync; the clouds' share is Cloud Shadows' shadows at full opacity, from the
		// volumetric layer. GroundSunTint and CloudLitSun, its stand-ins, do not apply under it. Off until reviewed.
		bool groundSunFromModel = false;
		// The ground's ambient from this model (weather framework W3.5 step 1): the light about the camera the fog and the
		// clouds take their sky light from, per axis as the game's directional ambient, set outright by Sky Sync; the sky
		// no longer follows the game's ambient (AuthoredBrightness, NightFollowFade). Off until reviewed.
		bool ambientFromModel = false;
		// The ground's moonlight from this model (weather framework W3.5 step 2): by night the sky's own moon at the camera
		// through the atmosphere, set outright by Sky Sync; the clouds' shadows follow the moon at full opacity. Off until
		// reviewed.
		bool groundMoonFromModel = false;
		// How far the physical sky's overall brightness follows the game's authored ambient light (log ratio share).
		// The game keeps its authored sunlight and ambient (NAC); a sky far darker than that ambient makes auto exposure
		// lift the scene and dims the sky-cube ambient. Hue and gradients stay physical. 0 is physical.
		float authoredBrightness = 0.8f;
		// Share of the cloud color taken from the atmosphere's light; the authored brightness stays.
		float cloudRelight = 0.5f;
		float sunGlare = 1.0f;
		float starBrightness = 1.0f;
		// The sun and moon the sky draws itself outdoors. The disc's angular diameter (degrees; the real sun
		// 0.53) and its mean luminance over a white surface lit by the same sunlight: physically pi over its solid angle,
		// about 46,000 at 0.53 degrees, which bloom, local exposure and the anti-aliasing cannot carry.
		float sunDiameter = 0.53f;
		float sunDiscBrightness = 2000.0f;
		// Atmosphere.
		float haze = 1.0f;
		bool weatherHaze = true;
		float ozone = 1.0f;
		float groundAlbedo = 0.3f;
		float multipleScattering = 1.0f;
		// Night.
		float moonBrightness = 1.0f;
		// The sky's moon above the atmosphere is the climate's sun (the fixed calibration's) at the real full moon's share
		// and its phase's (W2.5 night; the only moon since W3.1), times this: EV over the real full moon (1/400000 of the sun): 9 puts it at about 1/800 of the sun, between NAC's moon (1/500)
		// and the real one, which no exposure range spans.
		float moonExposure = 9.0f;
		// The moon calibrated to the clear night (weather framework W3.5 step 3): the clear-sky reference's night sunlight
		// as the full moon where the noon sun stands, Allen's phase law on top; MoonExposure does not apply. Off until
		// reviewed.
		bool moonFromClearNight = false;
		// The follow of the game's ambient (authoredBrightness) fades out as the sun goes 11.5 degrees under the horizon,
		// so the night sky is the moonlit one (W2.5 night, on since the W2.5 review).
		bool nightFollowFade = true;
		// The moon's disc the sky draws: its mean luminance over a white surface lit by its own light. The game's
		// moon is drawn about six times wider than the real one, where physically its disc would sit about 1300 times above
		// that surface, far past the tone curve, so its texture would be lost. Under NAC's moonlight 30 matches the weather's
		// moon, 50 sits a little brighter with the maria intact and 80 starts to wash them out (2026-12-02, w03b_moon).
		float moonDiscBrightness = 50.0f;
		float nightAirglow = 0.002f;
		// Sun illuminance (FO4 light units) until the sun light has been measured once.
		float sunIlluminance = 3.0f;
		// Fog: the weather's fog as a physical height fog lit by the sun, moon and sky, with the atmosphere's haze.
		bool fog = true;
		float fogDensity = 1.0f;
		float fogPhase = 0.5f;
		float fogAlbedo = 0.9f;
		// Share of the fog's ambient light taken from the game's authored ambient (DALC) rather than the physical sky,
		// so the haze matches the scene's NAC lighting (the physical twilight sky would tint it magenta).
		float fogGameAmbient = 0.75f;
		// Share of the game's own fog amount and color in covered weathers outdoors (Fog.hlsli StockShare).
		float coveredStockFog = 1.0f;
		// Fog color from the sky along the view (Fog.hlsli SkyMatch, SkyFog.hlsli): covered weathers' authored fog color,
		// and the ambient part of clear weathers' haze.
		float skyMatchedFog = 1.0f;
		float skyMatchedHaze = 1.0f;
		// Volumetric light: the fog near the camera as froxels lit through the sun's shadows.
		bool volumetric = true;
		float volumetricRange = 250.0f;  // m
		// 0 low (24-pixel tiles, 48 slices), 1 high (16, 64), 2 ultra (12, 96).
		std::uint32_t volumetricQuality = 1;
		float volumetricHistory = 0.9f;
		float volumetricNoise = 0.35f;
		float volumetricNoiseSize = 40.0f;  // m
		bool volumetricCheckerboard = false;
		bool volumetricAdaptive = true;
		float volumetricBudget = 1.0f;  // ms
		float nativeGodrays = 0.0f;
		// Local lights in the froxel volume (Light Limit Fix clusters, with local shadows), and interiors.
		bool volumetricLocalLights = true;
		float localLightScattering = 1.0f;
		float localLightPhase = 0.3f;
		bool volumetricInteriors = true;
		// Cloud shadows in the fog and the aerial perspective (crepuscular rays), from the active cloud provider.
		bool cloudShadows = true;
		float cloudShadowStrength = 1.0f;
		float interiorFogDensity = 1.0f;
		// Volumetric clouds (P6): a 2.5D layer whose coverage and type follow the weather.
		bool volumetricClouds = true;
		float cloudCoverage = 1.0f;      // scale of the weather's coverage
		bool cloudPrecipitation = true;  // rain and snow weathers take the volumetric clouds too (their classes); off keeps their 2D layers
		float cloudShapeSize = 9.0f;     // km per shape noise tile
		// The edge noise: a 0.85 km tile eroding 0.55 (2026-12-01, from 0.7 and 0.4): smaller lobes, closer to the 4K
		// references, and fewer, more broken clouds on fair days, which the user had found too cloudy.
		float cloudDetailSize = 0.85f;  // km per detail noise tile
		float cloudDetail = 0.55f;      // edge erosion
		// Primary ray-march steps: 48 (2026-12-01, from 64), about 0.3 ms less at 4K with no visible change at 1:1.
		std::uint32_t cloudSteps = 48;
		// Scale of the sky light on the clouds: 0.8 (2026-12-01, from 1) with the sky occlusion and the ground light.
		float cloudAmbient = 0.8f;
		// Scale of the diffusion term (light scattered many times inside the cloud). 3.4 (2026-11-30, from 2.5): the lit
		// faces of a thick cloud reflect about 0.85 of the sunlight, and the denser bodies keep their brightness; 3.8
		// (2026-12-01) with the steeper falloff below.
		float cloudMultipleScattering = 3.8f;
		float cloudNoiseBlur = 1.0f;     // scale of the noise filter's footprint (1: one pixel)
		float cloudLayerPull = 0.25f;    // pull of the game's 2D layer coverage
		float cloudDistance = 60.0f;     // km
		bool cloudReplaceLayers = true;  // the volumetric clouds replace the weather's 2D layers and their shadows
		bool cloudFreeze = false;        // development: the clouds hold still (the same clouds in every capture)
		std::uint32_t cloudCapture = 0;  // development: each new value writes the next 16 frames of the clouds' history to disk
		// Cloud bodies (C1-C2b, T1): distinct clouds from a cell map with clear sky between, flat bases and domed tops,
		// against the smooth coverage field whose noise peaks scatter crumbs over the whole sky. On by default since
		// 2026-12-01 (the user's pick of the second lighting review, which was shot with them).
		float cloudBodies = 1.0f;
		float cloudBodyFill = 0.6f;      // the coverage inside a body (fair weather; cloudier skies fill more)
		float cloudBodyTop = 1.0f;       // scale of the cloud tops
		float cloudFragments = 1.0f;     // the fragments between the bodies (1: the fair-weather smooth field)
		float cloudTypeProfiles = 1.0f;  // the cloud types' own profiles and shaping (0: the cumulus and stratocumulus ones alone)
		// The high cloud layers (photographic textures, Data/Shaders/FO4/Atmosphere/HighClouds).
		std::uint32_t cloudMidTexture = 1;  // which altocumulus photograph (1, soft rows: the user's pick on 2026-11-30)
		float cloudHighShading = 0.6f;      // how much of the photographs' own shading lies over the lighting
		// The middle and high clouds by genus (weather framework W3.6; FO4/Atmosphere/CloudTraceCS.hlsl HighLayer): every genus the
		// description names, each with its texture and its optical depth from the description. Off until reviewed.
		bool cloudUpperGenera = false;
		// The sheets pass the light to what lies below them (W3.6 step 2): their shadows on the ground, on the volumetric clouds
		// and on the middle sheet. Off until reviewed.
		bool cloudSheetLight = false;
		// The high sheet scatters as ice crystals, with the 22 degree halo (W3.6 step 3b). Off until reviewed.
		bool cloudIcePhase = false;
		std::uint32_t cloudAltostratusTexture = 0;   // 0 a smooth sheet, 1 striated and thin
		std::uint32_t cloudCirrusTexture = 0;        // 0 the photograph (fibratus), 1 hooked (uncinus)
		std::uint32_t cloudCirrostratusTexture = 0;  // 0 an even veil (nebulosus), 1 fibrous (fibratus)
		std::uint32_t cloudCirrocumulusTexture = 0;  // 0 even grains, 1 grains in rows (undulatus)
		float cloudAccumulation = 0.9f;              // the history's share where a texel is traced again (0.9: about twenty frames)
		std::uint32_t cloudResolution = 0;           // the clouds' history: 0 half the screen's resolution (traced at a quarter), 1 full (traced at half)
		float cloudCurl = 0.0f;                      // km the detail noise's samples are swirled by (HZD's curl distortion)
		float cloudPenetration = 0.0f;               // light carried deep into the clouds (Nubis 2017's attenuation clamp; 0.7 there)
		// The second lighting review's defaults (2026-12-01, the user's pick): backlit clouds glow at their thin parts and
		// edges while the thick bodies darken (the forward bias fading over 20 optical depths combines the glow and the
		// silver lining), the sky light follows the cloud above and the face toward the eye, the ground lights the bases.
		float cloudForwardFade = 20.0f;       // the optical depth over which the diffused light's forward bias fades (0: it grows instead)
		float cloudForwardScattering = 0.7f;  // the eccentricity of the light diffused through the clouds (Wrenninge's octaves, UE5)
		float cloudSkyOcclusion = 1.0f;       // the sky light dimmed by the cloud above a point (Nubis Cubed, HDRP); 0: by height only
		float cloudMultipleFalloff = 1.3f;    // how fast the diffused light falls off with the optical depth toward the light (1: two-stream diffusion)
		float cloudPowder = 0.0f;             // the diffused light building up below a lit surface (HZD's powder effect)
		float cloudDetailFine = 0.35f;        // a finer octave of the edge noise (a third of its tile) mixed in
		float cloudLightErosion = 1.0f;       // the light sees the drawn cloud: mean erosion on its cheap samples, the edge noise on its near ones
		std::uint32_t cloudLightSamples = 6;  // samples toward the light per step, at doubling distances
		float cloudLightStep = 0.05f;         // km to the first of them
		float cloudSkyDirection = 1.0f;       // the sky light on a surface facing back along the view (L1 harmonics) over the sphere's mean
		float cloudEdgeSharpness = 1.0f;      // how much narrower the edge's ramp is inside the solid bodies (1: the user's pick, 2026-12-01)
		// How far the diffused light deep in a cloud turns to the sky light's colour: an art parameter (physically 0; W3.3 step 6),
		// 0.5 to make decks as grey as NAC's (2026-12-01).
		float cloudDeepTint = 0.5f;
		// The clouds' multiply scattered light from diffusion theory (weather framework W3.3 step 4b; FO4/Atmosphere/CloudTraceCS.hlsl):
		// the light about a point by how much cloud lies toward the light and beyond it, plus its net flow along the light,
		// instead of CloudMultipleScattering's lit-face fluence everywhere. Off until reviewed.
		bool cloudDiffusion = false;
		// The clouds' forward diffraction peak lights as the beam does (W3.6 step 3a): the beam that lights the scene crosses
		// the droplet phase function's share of the optical depth outside its peak. Off until reviewed.
		bool cloudForwardPeak = false;
		std::uint32_t cloudDebugView = 0;  // development views: 1 the optical depth toward the light, 2 the light alone, 3 the sky light alone, 4 the opacity
		// The W0 review's cloud shape kept for later (2026-12-02): from the parked WIP (1981995c), decided with the weather
		// profiles' largest cloud sizes (W5). The other W0 fixes are part of the model.
		bool fixCloudCellSize = false;  // a cloud's size averaged over the weather map's cells, not the strongest cell's
		// Quality.
		std::uint32_t skyViewSteps = 48;
	};

	inline constexpr settings::Schema kSchema{
		std::tuple{
			settings::Field{ "SkyBrightness", "Sky brightness", &Settings::skyBrightness, {}, settings::Range{ 0.1f, 4.0f } }.Help("Scale of the physical sky's radiance."),
			settings::Field{ "AuthoredBlend", "Weather sky colors", &Settings::authoredBlend, {}, settings::Range{ 0.0f, 1.0f } }.Help("0 draws the physical sky; 1 keeps the weather's authored sky colors (NAC, vanilla)."),
			settings::Field{ "WeatherSkyBlend", "Overcast weathers keep their sky", &Settings::weatherSkyBlend, {}, settings::Range{ 0.0f, 1.0f } }.Help("Cloudy, rainy, snowy and foggy weathers, and any whose authored sky is grey, keep this share of their authored sky; the clear-sky model cannot light cloud cover or precipitation yet. Tinted skies (radiation storms) and interiors always keep theirs. 0 gives covered weathers the physical sky."),
			settings::Field{ "GroundSunTint", "Ground sunlight hue from the sky", &Settings::groundSunTint, {}, settings::Range{ 0.0f, 1.0f } }.Help("How far the sunlight on the ground takes the hue of the physical sky's sun where you stand (its light through the atmosphere, as upstream Physical Sky lights the ground), keeping the weather's brightness (NAC's): 0 the weather's hue, 1 the sky's. Not the moonlight. Needs Sky Sync."),
			settings::Field{ "GroundSunFromModel", "Ground sunlight from the sky model", &Settings::groundSunFromModel }.Help("The sunlight on the ground is this model's sun where you stand: the sky's own sun (the climate's calibrated sun, raised by the twilight lift as the sky's is) through the atmosphere to you, its colour and brightness alike, so the ground reddens and dims with the sky at a low sun and the haze. The clouds take their share as shadows at full opacity, from the volumetric clouds' own transmittance to the sun (as UE's clouds shadow surfaces at strength 1): a cloud deck lets no direct sun through, broken clouds cast their shadows. The fog takes the same sunlight. The weather's own sunlight (NAC's) is not used, nor Ground sunlight hue and Sunlight through the clouds, which stood in for it. Needs Sky Sync, Cloud Shadows and the volumetric clouds; the game's light stays without them. Weather framework W3.4, off until reviewed."),
			settings::Field{ "AmbientFromModel", "Ambient light from the sky model", &Settings::ambientFromModel }.Help("The ambient light on the ground is this model's: the sky's and the ground's light about you, under a cloud deck the light under it, as the fog and the clouds take it; a surface facing up gets the sky's, facing down the ground's, sideways between. It replaces the weather's directional ambient (NAC's). The sky then no longer follows the game's ambient (Sky brightness follows the game's ambient and its night fade do nothing): sky and ground are in the same light, and their brightness on screen is the exposure's. Image-based lighting keeps this level on surfaces (the ambient sets their brightness, the IBL only its hue); its reflections in the DALC + Sky modes add the drawn sky on top, as they do with the weather's ambient. Needs Sky Sync. Weather framework W3.5, off until reviewed."),
			settings::Field{ "GroundMoonFromModel", "Ground moonlight from the sky model", &Settings::groundMoonFromModel }.Help("By night the moonlight on the ground is this model's moon where you stand: the sky's own moon (the climate's sun at the full moon's share, its phase's and Moon exposure) through the atmosphere to you, so the phase reaches the ground (the weather's night light is the same at every phase) and the haze and a low moon dim and redden it. The clouds' shadows follow the moon at full opacity, from the volumetric clouds' transmittance toward it. The weather's own night light (NAC's) is not used. Needs Sky Sync, Cloud Shadows and the volumetric clouds; the game's light stays without them. Weather framework W3.5, off until reviewed."),
			settings::Field{ "CloudLitSun", "Sunlight through the clouds", &Settings::cloudLitSun, {}, settings::Range{ 0.0f, 1.0f } }.Help("How far the sunlight on the ground is the clear sky's sun through the clouds overhead, its mean the weather's (NAC's). Cloud Shadows takes its opacity from the clouds around you: broken clouds cast their full shadow, an even cover none (it would only dim the whole ground, which the weather's sunlight already does), and the sun is raised so that its mean over the 8 km around you stays the weather's, never above the clear sky's sun at this hour. The fog is lit by the same sunlight. 0 keeps the weather's dimmed sunlight under shadows at the weather's opacity, so cloudy weathers are dimmed twice. Fades out near the horizon. Needs Sky Sync and Cloud Shadows."),
			settings::Field{ "CoveredSkyGrey", "Overcast skies keep only their brightness", &Settings::coveredSkyGrey }.Help("The authored sky that cloudy, rainy, snowy and foggy weathers keep (Overcast weathers keep their sky) gives only its brightness: its colour, and its 2D clouds', is the hue of the light a cloud deck passes on, the light on a level surface under the physical clear sky (the sun and moon at their elevation plus the sky's light). The base game's rain sky is saturated cyan. The fog over the sky follows, and so does the fog on the ground where it takes its colour from the sky (Fog color from the sky). Tinted skies (radiation storms, dust), interiors and Weather sky colors keep their colours. A stopgap until the cloud decks (weather framework W3), off: it also greys the blue between a cloudy weather's cumulus."),
			settings::Field{ "CloudDeckSky", "Overcast sky from the cloud deck", &Settings::cloudDeckSky }.Help("Cloudy, rainy, snowy and foggy weathers take their sky from the cloud deck their low layer forms instead of their authored sky: the deck passes the sun's, the moon's and the sky's light by its optical depth (delta-Eddington), its base shines as the CIE overcast sky where the volumetric clouds no longer reach, and the air under it is lit by that base and the ground. Weathers that keep their layers (radiation storms, dust) keep their authored sky. In every weather the air and the fog in front of the volumetric clouds scatter their own light over them instead of letting the sky behind show through, and the haze reaches as far as the clouds. The weather no longer greys the sun above the atmosphere (as SunFromClearSky): the deck takes the light away instead. The fog's light is the model's too: the sun and moon through the deck and the light under it, without the authored fog colour or the game's ambient (FogGameAmbient). Weather framework W3.2, off until reviewed."),
			settings::Field{ "ModelFog", "Fog from the model", &Settings::modelFog }.Help("Outdoors the fog takes its light from the model alone. So far its sky light: the light the sky (and the ground, and under a cloud deck its base) sends from every direction, weighted by the fog's forward scattering, as Unreal's volumetric fog takes its sky light; toward a low sun the fog takes the brighter sky around it, away from it the bluer sky behind you. It replaces the game's ambient (Fog ambient from the game, which the clouds' sky light leaves too) and the sky drawn along the view (Haze light from the sky). And the haze on the ground is the weather's visibility, as the sky's: the climate's clear sky's (its record's fog) over the visibility, so one value sets both. The weather's record then gives the visibility from how dense its fog is beyond the first few metres, not from where it reaches half: a fog weather's immediate veil no longer counts as eight times the clear sky's haze. The rest of the fog comes from the weather's description too: the veil right in front of the camera (Near veil, from where the game's fog starts: Near veil starts), the most the haze may hide (Haze's greatest opacity) and how high the haze reaches over the sky (Haze top), so the renderer no longer reads the weather's record. A fog layer of water droplets may lie on the ground (Fog layer: extinction and depth, from the fog template): above you it hides the clouds and the sun as it deepens and turns their light into the even light of a foggy day, the cloud deck's way, so fog weathers no longer swap their volumetric clouds for the 2D layers. Weather framework W3.3, off until reviewed; meant with Overcast sky from the cloud deck."),
			settings::Field{ "SunFromClearSky", "Sun brightness from the clear sky", &Settings::sunFromClearSky }.Help("The weather does not dim the physical sky's sun: its grey factor (its day sunlight over the clear-sky reference's) is 1. Off lets cloudy and rainy weathers dim it, standing in for their clouds until the cloud decks do (weather framework W3); CloudDeckSky holds it at 1 too. The sun above the atmosphere is white and set once per climate: the clear-sky reference's day sunlight (its record, as light with the day imagespace's HDR sunlight scale) over the transmittance at the climate's noon sun, so at noon on a clear day the sky's sun is the game's; nothing depends on the hour, a load or where you were."),
			settings::Field{ "AuthoredBrightness", "Follow authored brightness", &Settings::authoredBrightness, {}, settings::Range{ 0.0f, 1.0f } }.Help("How far the sky's overall brightness follows the game's authored ambient light (NAC, vanilla), so sky and scene stay consistent; colors and gradients stay physical. 0 is physical."),
			settings::Field{ "CloudRelight", "Cloud relighting", &Settings::cloudRelight, {}, settings::Range{ 0.0f, 1.0f } }.Help("How much of the cloud color comes from the atmosphere's sun, moon and sky light; the authored brightness stays."),
			settings::Field{ "SunGlare", "Sun glare", &Settings::sunGlare, {}, settings::Range{ 0.0f, 2.0f } }.Help("Scale of the weather's sun glare billboard; the physical sky already holds the aureole."),
			settings::Field{ "StarBrightness", "Star brightness", &Settings::starBrightness, {}, settings::Range{ 0.0f, 4.0f } }.Help("Scale of the stars after atmospheric extinction."),
			settings::Field{ "SunDiameter", "Sun diameter", &Settings::sunDiameter, settings::Range{ 0.1f, 5.0f }, settings::Range{ 0.2f, 3.0f } }.Help("Angular diameter of the sun's disc the sky draws (Fix: the sky draws the sun and moon); the real sun is 0.53 degrees."),
			settings::Field{ "SunDiscBrightness", "Sun disc brightness", &Settings::sunDiscBrightness, settings::Range{ 1.0f, 100000.0f }, settings::Range{ 10.0f, 50000.0f } }.Help("The drawn disc's mean luminance over a white surface lit by the same sunlight, before the atmosphere dims and reddens it along the view. Physically it is pi over the disc's solid angle (about 46,000 at 0.53 degrees); lower keeps bloom and local exposure in range."),
			settings::Field{ "Haze", "Haze", &Settings::haze, {}, settings::Range{ 0.1f, 10.0f } }.Help("Aerosol density multiplier: whiter, brighter skies and redder sunsets."),
			settings::Field{ "WeatherHaze", "Haze from weather", &Settings::weatherHaze }.Help("Scales the aerosol density by one over the weather's visibility, the weather description's (its record's fog distance against the climate's clear sky's), so a clear day keeps the base haze in any game and foggier weathers add to it."),
			settings::Field{ "Ozone", "Ozone", &Settings::ozone, {}, settings::Range{ 0.0f, 3.0f } }.Help("Ozone absorption scale; it keeps the twilight sky blue."),
			settings::Field{ "GroundAlbedo", "Ground albedo", &Settings::groundAlbedo, {}, settings::Range{ 0.0f, 1.0f } }.Help("The ground's albedo, one for the whole model: in the sky's multiple scattering, between the ground and a cloud deck's base, and lighting the volumetric clouds' bases from below (the sunlit ground's reflection; weather framework W3.7 merged Cloud ground light into it)."),
			settings::Field{ "MultipleScattering", "Multiple scattering", &Settings::multipleScattering, {}, settings::Range{ 0.0f, 2.0f } }.Help("Scale of the higher scattering orders."),
			settings::Field{ "MoonBrightness", "Moon sky brightness", &Settings::moonBrightness, {}, settings::Range{ 0.0f, 10.0f } }.Help("Scale of the moonlit sky against the game's moonlight."),
			settings::Field{ "MoonExposure", "Moon exposure", &Settings::moonExposure, {}, settings::Range{ 0.0f, 14.0f } }.Help("The moon that lights the sky, the fog and the clouds is the climate's sun at the real full moon's share (1/400000) times its phase's (half moon about a tenth) and this, in EV: no exposure range spans the real moon (18 EV under the sun); 9 puts it at about 1/800 of the sun. The ground keeps the game's moonlight. Not used under Moon from the clear night."),
			settings::Field{ "MoonFromClearNight", "Moon from the clear night", &Settings::moonFromClearNight }.Help("The moon is calibrated as the sun is: the sun from the climate's clear-sky weather's day sunlight, the moon from the same weather's night sunlight, as the full moon standing where the noon sun stands (a full moon at midnight is about as high as the sun at noon); its phase follows Allen's law (half moon about a tenth, a crescent about a hundredth). The moon then keeps the ratio to the game's lamps, windows and stars their authors gave the night, which no exposure could restore (it acts on the whole frame); Moon exposure is not used. The sky, the fog, the clouds and, with Ground moonlight from the sky model, the ground take this moon. Weather framework W3.5, off until reviewed."),
			settings::Field{ "NightFollowFade", "Night sky without the follow", &Settings::nightFollowFade }.Help("Follow authored brightness fades out as the sun sets, gone 11.5 degrees under the horizon, so the night sky is the one its moon and airglow light instead of one lifted to the game's night ambient (the base game's is 1/13 of its day)."),
			settings::Field{ "MoonDiscBrightness", "Moon disc brightness", &Settings::moonDiscBrightness, settings::Range{ 0.0f, 10000.0f }, settings::Range{ 1.0f, 2000.0f } }.Help("The moon's mean luminance (its phase texture, without the glow the texture paints around it) over a white surface lit by the game's moonlight (Fix: the sky draws the sun and moon). Physically about 1300 at the game's moon size, which would wash its texture out; under NAC's moonlight 30 matches the weather's moon and 50 sits a little brighter with the maria intact."),
			settings::Field{ "NightAirglow", "Night airglow", &Settings::nightAirglow, {}, settings::Range{ 0.0f, 0.05f } }.Help("Faint sky radiance that keeps moonless nights from going black."),
			settings::Field{ "SunIlluminance", "Fallback sun illuminance", &Settings::sunIlluminance, {}, settings::Range{ 0.1f, 20.0f } }.Help("Sun illuminance used until the climate's sun has been read (the first frames after a load)."),
			settings::Field{ "Fog", "Physical fog", &Settings::fog }.Help("Replaces the stock distance fog with the atmosphere's haze and a height fog shaped by the weather and lit by the sun, moon and sky."),
			settings::Field{ "FogDensity", "Fog density", &Settings::fogDensity, {}, settings::Range{ 0.0f, 4.0f } }.Help("Scale of the weather's fog density; in cloudy, rainy, snowy and foggy weathers outdoors it scales the game's own fog."),
			settings::Field{ "FogPhase", "Fog forward scattering", &Settings::fogPhase, {}, settings::Range{ 0.0f, 0.95f } }.Help("Henyey-Greenstein anisotropy: higher brightens fog toward the sun."),
			settings::Field{ "FogGameAmbient", "Fog ambient from the game", &Settings::fogGameAmbient, {}, settings::Range{ 0.0f, 1.0f } }.Help("Share of the fog's ambient light from the game's authored ambient instead of the physical sky; keeps the haze in the scene's lighting. Outdoors the sky-matched haze light replaces it by its own share (Haze light from the sky)."),
			settings::Field{ "CoveredStockFog", "Stock fog in covered weathers", &Settings::coveredStockFog, {}, settings::Range{ 0.0f, 1.0f } }.Help("Share of the game's own fog amount and color outdoors in cloudy, rainy, snowy and foggy weathers; the volumetric light keeps its local lights and shafts."),
			settings::Field{ "SkyMatchedFog", "Fog color from the sky (covered weathers)", &Settings::skyMatchedFog, {}, settings::Range{ 0.0f, 1.0f } }.Help("Share of the fog color taken from the sky behind each surface in cloudy, rainy, snowy and foggy weathers outdoors, so distant buildings fade into the sky instead of standing out brighter than it."),
			settings::Field{ "SkyMatchedHaze", "Haze light from the sky (clear weathers)", &Settings::skyMatchedHaze, {}, settings::Range{ 0.0f, 1.0f } }.Help("Share of the haze's ambient light taken from the sky along the view in clear weathers, so distant terrain fades into the sky's color."),
			settings::Field{ "FogAlbedo", "Fog albedo", &Settings::fogAlbedo, {}, settings::Range{ 0.0f, 1.0f } }.Help("Share of the fog's extinction that scatters light rather than absorbing it."),
			settings::Field{ "Volumetric", "Volumetric light", &Settings::volumetric }.Help("Fog near the camera as a froxel volume lit through the sun's cascades: light shafts through trees and buildings."),
			settings::Field{ "VolumetricRange", "Volumetric range", &Settings::volumetricRange, {}, settings::Range{ 50.0f, 800.0f } }.Help("Metres the froxel volume reaches; the analytic fog takes over beyond."),
			settings::Field{ "VolumetricQuality", "Volumetric quality", &Settings::volumetricQuality, {}, settings::Range{ 0u, 2u } }.Help("0 low (24-pixel tiles, 48 slices), 1 high (16, 64), 2 ultra (12, 96)."),
			settings::Field{ "VolumetricHistory", "Temporal accumulation", &Settings::volumetricHistory, {}, settings::Range{ 0.0f, 0.97f } }.Help("Share of the reprojected previous frame in each froxel; higher is smoother and slower to react."),
			settings::Field{ "VolumetricNoise", "Fog detail", &Settings::volumetricNoise, {}, settings::Range{ 0.0f, 1.0f } }.Help("Strength of the wind-driven noise that breaks the fog up."),
			settings::Field{ "VolumetricNoiseSize", "Fog detail size", &Settings::volumetricNoiseSize, {}, settings::Range{ 5.0f, 200.0f } }.Help("Metres per noise cell."),
			settings::Field{ "VolumetricCheckerboard", "Half-rate injection", &Settings::volumetricCheckerboard }.Help("Lights half the froxels each frame in a checkerboard and reprojects the rest: about half the injection cost."),
			settings::Field{ "VolumetricAdaptive", "Adaptive quality", &Settings::volumetricAdaptive }.Help("Coarsens the froxel tiles while the volume exceeds its budget and refines them when it has room."),
			settings::Field{ "VolumetricBudget", "Volumetric budget", &Settings::volumetricBudget, {}, settings::Range{ 0.25f, 4.0f } }.Help("GPU milliseconds the adaptive quality aims for."),
			settings::Field{ "NativeGodrays", "Native godrays", &Settings::nativeGodrays, {}, settings::Range{ 0.0f, 1.0f } }.Help("Scale of the game's NVIDIA godrays while the volumetric light runs (needs Sky Sync); 0 avoids doubled shafts. Covered weathers keep their authored godrays."),
			settings::Field{ "VolumetricLocalLights", "Local lights in fog", &Settings::volumetricLocalLights }.Help("Lamps, fires and spotlights scatter in the volumetric fog, shadowed by their local shadow maps (needs Light Limit Fix)."),
			settings::Field{ "LocalLightScattering", "Local light scattering", &Settings::localLightScattering, {}, settings::Range{ 0.0f, 8.0f } }.Help("Scale of the local lights' scattering in the fog."),
			settings::Field{ "LocalLightPhase", "Local light anisotropy", &Settings::localLightPhase, {}, settings::Range{ 0.0f, 0.9f } }.Help("Henyey-Greenstein anisotropy of the local lights' scattering without Fog from the model; under it the lamps scatter as the sun does, by the fog's own medium (the description's aerosol, the fog layer's droplets), as Unreal's volumetric fog lights every light with one scattering distribution (weather framework W3.7)."),
			settings::Field{ "CloudShadows", "Cloud shadows in the air", &Settings::cloudShadows }.Help("The clouds shadow the volumetric fog and the distant haze: crepuscular rays through cloud gaps (the volumetric clouds' own shadows; the 2D layers' need Cloud Shadows)."),
			settings::Field{ "CloudShadowStrength", "Cloud shadow strength", &Settings::cloudShadowStrength, {}, settings::Range{ 0.0f, 1.0f } }.Help("How much of the clouds' opacity shadows the air."),
			settings::Field{ "VolumetricInteriors", "Interior fog", &Settings::volumetricInteriors }.Help("Interiors get the volumetric fog from their lighting's fog, lit by local lights."),
			settings::Field{ "InteriorFogDensity", "Interior fog density", &Settings::interiorFogDensity, {}, settings::Range{ 0.0f, 8.0f } }.Help("Scale of the interior fog's density."),
			settings::Field{ "VolumetricClouds", "Volumetric clouds", &Settings::volumetricClouds }.Help("Ray-marched 3D clouds over the sky, their coverage, type and height following the weather's class (rain and snow too, see Clouds in rain and snow); radiation storms, dust and other tinted skies keep their 2D clouds."),
			settings::Field{ "CloudCoverage", "Cloud coverage", &Settings::cloudCoverage, {}, settings::Range{ 0.0f, 2.0f } }.Help("Scale of the weather's cloud coverage."),
			settings::Field{ "CloudPrecipitation", "Clouds in rain and snow", &Settings::cloudPrecipitation }.Help("Rain and snow weathers draw the volumetric clouds (their classes' decks) in place of their 2D layers; off keeps the 2D layers there. Radiation storms always keep theirs."),
			settings::Field{ "CloudShapeSize", "Cloud shape size", &Settings::cloudShapeSize, {}, settings::Range{ 1.0f, 40.0f } }.Help("Kilometres per tile of the shape noise."),
			settings::Field{ "CloudDetailSize", "Cloud detail size", &Settings::cloudDetailSize, {}, settings::Range{ 0.1f, 4.0f } }.Help("Kilometres per tile of the edge noise."),
			settings::Field{ "CloudDetail", "Cloud edge erosion", &Settings::cloudDetail, {}, settings::Range{ 0.0f, 1.0f } }.Help("How much the edge noise eats into the clouds."),
			settings::Field{ "CloudSteps", "Cloud ray-march steps", &Settings::cloudSteps, {}, settings::Range{ 16u, 256u } }.Help("Primary steps through the cloud layer along the horizon; steep rays, which cross it in a few kilometres, take down to half."),
			settings::Field{ "CloudAmbient", "Cloud sky light", &Settings::cloudAmbient, {}, settings::Range{ 0.0f, 4.0f } }.Help("Scale of the sky's light on the clouds."),
			settings::Field{ "CloudMultipleScattering", "Cloud multiple scattering", &Settings::cloudMultipleScattering, {}, settings::Range{ 0.0f, 4.0f } }.Help("Scale of the light scattered many times inside the clouds: brighter, softer cloud bodies."),
			settings::Field{ "CloudNoiseBlur", "Cloud noise blur", &Settings::cloudNoiseBlur, {}, settings::Range{ 0.25f, 16.0f } }.Help("Width the cloud noise is filtered over, in pixels: higher is softer and steadier, lower is sharper and noisier."),
			settings::Field{ "CloudLayerPull", "Follow the game's clouds", &Settings::cloudLayerPull, {}, settings::Range{ 0.0f, 1.0f } }.Help("How far the coverage follows the share of sky the weather's own 2D cloud layers cover (needs Cloud Shadows; only while the 2D layers stay)."),
			settings::Field{ "CloudDistance", "Cloud distance", &Settings::cloudDistance, {}, settings::Range{ 10.0f, 200.0f } }.Help("Kilometres to the farthest traced cloud; they fade out before it."),
			settings::Field{ "CloudBodies", "Cloud bodies", &Settings::cloudBodies, {}, settings::Range{ 0.0f, 1.0f } }.Help("Distinct clouds of varied size in groups, with clear sky between, flat bases and domed tops (1); 0 keeps the smooth coverage field."),
			settings::Field{ "CloudBodyFill", "Cloud body fill", &Settings::cloudBodyFill, {}, settings::Range{ 0.2f, 0.8f } }.Help("How solid the clouds are inside: lower leaves more of the shape noise's billows and gaps, higher rounder, smoother clouds."),
			settings::Field{ "CloudBodyTop", "Cloud body height", &Settings::cloudBodyTop, {}, settings::Range{ 0.3f, 1.5f } }.Help("Scale of the cloud tops."),
			settings::Field{ "CloudFragments", "Cloud fragments", &Settings::cloudFragments, {}, settings::Range{ 0.0f, 2.0f } }.Help("The small broken clouds between the cloud bodies (cumulus humilis and fractus), from the shape noise at low coverage; 0 leaves clear sky between the bodies."),
			settings::Field{ "CloudTypeProfiles", "Cloud type profiles", &Settings::cloudTypeProfiles, {}, settings::Range{ 0.0f, 1.0f } }.Help("Each cloud type's own vertical profile and shaping (flat-topped stratocumulus, smooth stratus sheets); 0 keeps the cumulus and stratocumulus profiles alone."),
			settings::Field{ "CloudMidTexture", "Altocumulus photograph", &Settings::cloudMidTexture, {}, settings::Range{ 0u, 3u } }.Help("Which photograph the altocumulus layer takes: 0 Andes, 1 soft rows, 2 sheet, 3 thin."),
			settings::Field{ "CloudHighShading", "High cloud photo shading", &Settings::cloudHighShading, {}, settings::Range{ 0.0f, 1.0f } }.Help("How much of the photographs' own light and shade the high layers keep over the game's lighting."),
			settings::Field{ "CloudUpperGenera", "High clouds by genus", &Settings::cloudUpperGenera }.Help("Draws every middle and high cloud genus the weather's description names, not only altocumulus and cirrus: altostratus (a grey sheet that shows the sun as through ground glass where it is thin), cirrostratus (a whitish veil) and cirrocumulus (a sheet of small grains), each with its own texture, in patches of the sky by its coverage and as thick as the description's optical depth says (0: the genus's typical one). Genera at the same height add their optical depths, so through a transition one fades out while the next grows instead of switching halfway. Altocumulus and cirrus look as before. Weather framework W3.6, off until reviewed."),
			settings::Field{ "CloudIcePhase", "Ice crystals scatter as ice", &Settings::cloudIcePhase }.Help("The high clouds (cirrus, cirrostratus, cirrocumulus) are ice: their light scatters by an ice crystal's phase function instead of a water droplet's. The same forward diffraction peak, and outside it the distorted crystals' smooth lobe and the pristine crystals' 22 degree halo, its inner edge sharp and red, its outer side fading, as bright as the description's share of pristine crystals and the sheet's optical depth make it (no brightness factor). The sky's ambient takes the same light. Weather framework W3.6, off until reviewed."),
			settings::Field{ "CloudSheetLight", "High clouds shade what lies below", &Settings::cloudSheetLight }.Help("The middle and high cloud sheets take their share of the sun's and the moon's light before it reaches what lies below them, by the same optical depth they are drawn with: they cast shadows on the ground (Cloud Shadows), an altostratus dims the cumulus under it, and the high sheet shades the middle one. The light they scatter down, and the sky they hide, go into the sky's ambient as the sky draws them: the clouds' sky light, the fog, the light under a deck and (with Ambient light from the sky model) the ground's. Without it the light passes them as if they were not there. Weather framework W3.6, off until reviewed."),
			settings::Field{ "CloudAltostratusTexture", "Altostratus texture", &Settings::cloudAltostratusTexture, {}, settings::Range{ 0u, 1u } }.Help("0 a smooth grey sheet with faint waves, 1 a thinner sheet striated along the wind, blue where it is thinnest. Pictures by Seedream 5.5 looking straight up, made to tile by SkinTests/highcloud_photo.py. With High clouds by genus."),
			settings::Field{ "CloudCirrusTexture", "Cirrus texture", &Settings::cloudCirrusTexture, {}, settings::Range{ 0u, 1u } }.Help("0 the photograph (fibratus), 1 hooked strands (uncinus; Seedream 5.5, made to tile by SkinTests/highcloud_photo.py). With High clouds by genus."),
			settings::Field{ "CloudCirrostratusTexture", "Cirrostratus texture", &Settings::cloudCirrostratusTexture, {}, settings::Range{ 0u, 1u } }.Help("0 an even veil (nebulosus), 1 a fibrous veil (fibratus). Pictures by Seedream 5.5 looking straight up, made to tile by SkinTests/highcloud_photo.py. With High clouds by genus."),
			settings::Field{ "CloudCirrocumulusTexture", "Cirrocumulus texture", &Settings::cloudCirrocumulusTexture, {}, settings::Range{ 0u, 1u } }.Help("0 even small grains, 1 grains in rows (undulatus). Pictures by Seedream 5.5 looking straight up, made to tile by SkinTests/highcloud_photo.py. With High clouds by genus."),
			settings::Field{ "CloudAccumulation", "Cloud temporal accumulation", &Settings::cloudAccumulation, {}, settings::Range{ 0.0f, 0.95f } }.Help("How much of the previous frames each traced texel keeps: higher averages away more of the march's noise (grain), too high smears moving clouds."),
			settings::Field{ "CloudCurl", "Cloud edge swirl", &Settings::cloudCurl, {}, settings::Range{ 0.0f, 0.5f } }.Help("Kilometres the edge noise is swirled by (strongest at the base): breaks straight edges and adds turbulence; 0 leaves it off."),
			settings::Field{ "CloudPenetration", "Cloud light penetration", &Settings::cloudPenetration, {}, settings::Range{ 0.0f, 1.0f } }.Help("How much sunlight reaches deep into the clouds through forward scattering (the light falls off four times slower for this share): lit, luminous clouds and glowing edges against the sun; 0 leaves the plain falloff."),
			settings::Field{ "CloudSkyOcclusion", "Cloud sky occlusion", &Settings::cloudSkyOcclusion, {}, settings::Range{ 0.0f, 3.0f } }.Help("How much the cloud above a point dims the sky light reaching it: bright tops, darker bases and cores; 0 dims it by height only."),
			settings::Field{ "CloudMultipleFalloff", "Cloud light falloff", &Settings::cloudMultipleFalloff, {}, settings::Range{ 0.5f, 3.0f } }.Help("How fast the light diffused through a cloud falls off with depth: higher keeps the lit side bright and the shadowed side dark; 1 is two-stream diffusion."),
			settings::Field{ "CloudPowder", "Cloud powder", &Settings::cloudPowder, {}, settings::Range{ 0.0f, 1.0f } }.Help("How much dimmer the diffused light is right at a lit surface than a little inside it (HZD's powdered sugar look): rounded lobes with darker rims and brighter folds; 0 leaves it out."),
			settings::Field{ "CloudLightErosion", "Cloud light sample erosion", &Settings::cloudLightErosion, {}, settings::Range{ 0.0f, 1.0f } }.Help("How much the light sees the cloud that is drawn: the cheap density samples toward the light and the sky take the edge noise's mean erosion, and the light samples within a lobe's size take the edge noise itself, so the lobes shade one another. Without it the light sees a fatter, smooth cloud whose outer shell shadows the lit faces too, and the clouds turn one even grey; 0 leaves it off."),
			settings::Field{ "CloudLightSamples", "Cloud light samples", &Settings::cloudLightSamples, {}, settings::Range{ 3u, 12u } }.Help("Density samples toward the light at each step, at doubling distances: more reach farther or, with a shorter first step, resolve smaller lobes."),
			settings::Field{ "CloudLightStep", "Cloud light first step", &Settings::cloudLightStep, {}, settings::Range{ 0.01f, 0.2f } }.Help("Kilometres to the first density sample toward the light; the others double it."),
			settings::Field{ "CloudSkyDirection", "Cloud sky light direction", &Settings::cloudSkyDirection, {}, settings::Range{ 0.0f, 1.0f } }.Help("How much the sky light follows the part of the sky a cloud's visible face looks at (it faces back toward you on average): clouds toward a low sun take the bluer sky behind you in their shadows, clouds with the sun behind you the bright sky around it; 0 takes the whole sky's mean."),
			settings::Field{ "CloudDeepTint", "Cloud deep light colour", &Settings::cloudDeepTint, {}, settings::Range{ 0.0f, 1.0f } }.Help("How far the light diffused deep inside a cloud takes the colour of the sky light around it instead of the sun's: thick decks and the bases of large clouds go the grey of an overcast instead of the sun's warmth. 0 keeps the sun's colour throughout. An art parameter, not physics (weather framework W3.3 step 6): light scattered many times keeps the colour of the light that went in, the sun's and the sky's by their strength (the sky's comes in apart, as the clouds' sky light, and at noon the sun's diffused light outshines it tenfold), so physically this is 0; 0.5 was set to make decks as grey as NAC's (2026-12-01). A weather variable, so a weather or template can set its own."),
			settings::Field{ "CloudForwardPeak", "Forward peak lights as the sun", &Settings::cloudForwardPeak }.Help("Half of what a cloud takes from a beam is diffraction, which stays within a degree or two of the sun (for droplets and ice crystals much larger than the wavelength), so it lights the ground and the clouds below as the sun itself does. With it the cloud shadows, the high cloud sheets' and the cloud deck's direct light cross only the other half of their optical depth (the droplet phase function's own share outside its peak, Jendersie and d'Eon 2023), as delta-M scaling does: shadows stay under thin cirrostratus and altostratus and at the thin edges of cumulus, and the clouds below a thin veil keep their sunlight. What is seen does not change: the sheets and the sun's disc in the sky take the whole optical depth, the aureole stays drawn. Weather framework W3.6, off until reviewed."),
			settings::Field{ "CloudDeckAirLight", "Air light over the cloud deck", &Settings::cloudDeckAirLight }.Help("The air above a cloud deck sends part of the light the deck's bright top reflects back down onto it, more of the blue (Rayleigh scattering): the sky's light over the deck is the clear sky's with the ground's bounce off the air replaced by the deck top's, the surface-atmosphere coupling 1 / (1 - S R) (Tanre et al. 1979; the 6S code), S the air's spherical albedo over the deck from its scattering optical depth (the deck's delta-Eddington). Without it the light under the deck kept the colour of the clear day's light over it, warmer and dimmer than the volumetric clouds draw the deck (weather framework W3.7 review item 6: blue/red 0.93 against 0.99), where overcast skies are bluer than clear daylight (Lee and Hernandez-Andres 2005). The fog, the ground's ambient and the deck's dome take the light under the deck. Weather framework W3.7, off until reviewed."),
			settings::Field{ "CloudDiffusion", "Cloud light by diffusion", &Settings::cloudDiffusion }.Help("The light scattered many times inside the volumetric clouds follows diffusion theory, the cloud deck's two-stream solution: about a point it is brightest where much cloud lies beyond it to send the light back (4 times the sunlight just under a thick cloud's lit face), falls to twice the light the cloud passes at its base, and flows on along the light, so a base seen from below shines as a deck's does (the CIE overcast zenith) and a thin wisp, which scatters little, stays dim. It replaces Cloud multiple scattering's lit-face fluence (3.4) applied everywhere, which left thick clouds' sides and bases a quarter to a half darker than the theory and lit thin wisps as thick ones. The middle and high cloud sheets take the same formula (W3.6), as a slab seen at its middle with their particles' asymmetry (droplets in the middle sheet, ice in the high one), so a thin cirrostratus veil stays translucent instead of shining as a thick cloud's lit face. Weather framework W3.3, off until reviewed."),
			settings::Field{ "CloudEdgeSharpness", "Cloud edge sharpness", &Settings::cloudEdgeSharpness, {}, settings::Range{ 0.0f, 1.0f } }.Help("How much narrower the clouds' edges are, from clear to opaque (up to a tenth of the noise's ramp): crisper outlines and lobes; less toward the base, whose wisps stay soft. 0 leaves the noise's ramp."),
			settings::Field{ "CloudDebugView", "Cloud debug view", &Settings::cloudDebugView, {}, settings::Range{ 0u, 4u } }.Help("Development aid: 1 the optical depth toward the light (red within 2, green within 10, blue within 50), 2 the light alone, 3 the sky light alone, 4 the opacity alone (an even grey cloud: the outline's sharpness); 0 off."),
			settings::Field{ "CloudDetailFine", "Cloud fine detail", &Settings::cloudDetailFine, {}, settings::Range{ 0.0f, 1.0f } }.Help("A finer octave of the edge noise (a third of its tile) mixed into the erosion: texture within the lobes; it fades out with distance. 0 leaves it out."),
			settings::Field{ "CloudForwardScattering", "Cloud forward glow", &Settings::cloudForwardScattering, {}, settings::Range{ 0.0f, 0.8f } }.Help("How much the light diffused through a cloud keeps going forward: clouds between you and the sun glow, their thin edges most (the silver lining); 0 scatters it evenly."),
			settings::Field{ "CloudForwardFade", "Cloud forward glow depth", &Settings::cloudForwardFade, {}, settings::Range{ 0.0f, 64.0f } }.Help("Optical depth over which the forward glow fades into the cloud: small keeps it to the thin edges against the sun (a silver lining), 0 lets it grow with depth instead (whole clouds glow against the sun)."),
			settings::Field{ "CloudResolution", "Cloud resolution", &Settings::cloudResolution, {}, settings::Range{ 0u, 1u } }.Help("0: the clouds accumulate at half the screen's resolution (traced at a quarter); 1: at the full resolution (traced at half), sharper and about four times the trace's cost."),
			settings::Field{ "CloudFreeze", "Freeze the clouds", &Settings::cloudFreeze }.Help("Development aid: the clouds stop drifting with the wind and stay the same between captures."),
			settings::Field{ "CloudCapture", "Capture cloud frames", &Settings::cloudCapture, {}, settings::Range{ 0u, 999999u } }.Help("Development aid: each new value copies the next 16 consecutive frames of the clouds' history, its opacity and the trace to Documents/My Games/Fallout4/F4SE/FO4CommunityShaders/captures/clouds/<value> as raw half floats, with a manifest (the motion tests read them); 0 off."),
			settings::Field{ "CloudReplaceLayers", "Replace the 2D clouds", &Settings::cloudReplaceLayers }.Help("Where the volumetric clouds draw, the weather's 2D cloud layers fade out and the surfaces take the volumetric clouds' shadows (through Cloud Shadows)."),
			settings::Field{ "FixCloudCellSize", "Fix: cloud sizes blend between cells", &Settings::fixCloudCellSize }.Help("Review toggle (W0, cloud shapes): a cloud's size, which sets how deep its body is and how it is shaped, is averaged over the weather map's overlapping cells, weighted by their strength, instead of taken from the strongest cell alone. Off, the size jumps where two cells' strengths cross, which can step a cloud that spans both into blocks with straight sides (seen with per-weather limits on the largest clouds); with the default coverage only some outlines change. The weather map is rebuilt when this changes."),
			settings::Field{ "SkyViewSteps", "Sky-view steps", &Settings::skyViewSteps, {}, settings::Range{ 8u, 64u } }.Help("Ray-march steps of the per-frame sky-view LUT.") }
	};

	// The settings a weather (or "@template") may override, the "atmosphere" block (the Weather page, step 3; the list the
	// user reviewed on 2026-12-03 in SkinTests/refs/weather_overrides_list.md): looks that change with the weather and
	// blend smoothly through a transition. Not quality or cost, development, interiors, calibration, what would move the sun
	// or rescale the noise in a transition, nor what the clouds block already sets per weather.
	inline constexpr std::array<std::string_view, 35> kWeatherVariables{
		// Sky, sun and atmosphere.
		"SkyBrightness", "AuthoredBlend", "WeatherSkyBlend", "AuthoredBrightness", "CloudRelight", "SunGlare", "Haze", "GroundAlbedo",
		// Who decides the sun (W2's authority switches), so a switch can be on for some weathers or templates only.
		"SunFromClearSky", "GroundSunTint", "CloudLitSun",
		// Fog and volumetric light.
		"FogDensity", "FogPhase", "FogAlbedo", "FogGameAmbient", "CoveredStockFog", "SkyMatchedFog", "SkyMatchedHaze",
		"VolumetricNoise", "NativeGodrays", "LocalLightScattering", "LocalLightPhase", "CloudShadowStrength",
		// The clouds' shape, edges and the altocumulus photograph.
		"CloudBodyFill", "CloudBodyTop", "CloudFragments", "CloudDetail", "CloudCurl", "CloudEdgeSharpness", "CloudDetailFine", "CloudMidTexture",
		// The clouds' brightness and colour.
		"CloudAmbient", "CloudMultipleScattering", "CloudDeepTint", "CloudForwardScattering"
	};

	// The weather variables' kinds (weather framework W3.7, weather::VariableKind; SkinTests/refs/w3_design.md section 十三).
	// Art: named scales and looks, each acting in one place (UE's SkyAtmosphere Art Direction): the sky's radiance (its
	// SkyLuminanceFactor), the sun's glare billboard, the haze and fog amounts over the description's visibility (its
	// AerialPespectiveViewDistanceScale), the sky's light on the clouds and their multiple scattering, their deep light's
	// colour, the clouds' shadows in the air, the game's godrays, the fog's noise and the lamps' scattering in it (a
	// light's VolumetricScatteringIntensity). Old paths: what the W3 model chain replaces (CloudDeckSky, ModelFog,
	// GroundSunFromModel, AmbientFromModel; the description's aerosol for the fog's albedo and phase, which the lamps take
	// too under ModelFog), removed when its defaults change. The rest are the physical model's own parameters: the
	// ground's albedo and the volumetric clouds' shape and phase.
	inline constexpr std::array<std::string_view, 11> kWeatherArtVariables{
		"SkyBrightness", "SunGlare", "Haze", "FogDensity", "CloudAmbient", "CloudMultipleScattering", "CloudDeepTint", "CloudShadowStrength",
		"NativeGodrays", "VolumetricNoise", "LocalLightScattering"
	};
	inline constexpr std::array<std::string_view, 14> kWeatherOldPaths{
		"AuthoredBlend", "WeatherSkyBlend", "AuthoredBrightness", "CloudRelight", "SunFromClearSky", "GroundSunTint", "CloudLitSun",
		"FogGameAmbient", "CoveredStockFog", "SkyMatchedFog", "SkyMatchedHaze", "FogPhase", "FogAlbedo", "LocalLightPhase"
	};
}
