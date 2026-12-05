#ifndef FO4_ATMOSPHERE_ROWS_HLSLI
#define FO4_ATMOSPHERE_ROWS_HLSLI

// The rows of FO4SharedDataCB::AtmosphereData (27 float4; the LUT passes get the same rows in their own buffer). One
// definition for the writer (Atmosphere::BuildParams, which includes this file from C++) and the readers
// (Atmosphere::MakeParams and Atmosphere::MakeFrame, FO4/Atmosphere/Model.hlsli). Only the preprocessor is used here,
// so C++ and HLSL read it alike. Distances are km; light is in FO4 units (FO4's lights carry no 1/pi, so radiance is pi
// times the physical value).

// x bottom radius, y top radius, z camera altitude above the ground (clamped for the LUTs), w world units to km.
#define ATMOSPHERE_ROW_PLANET 0
// rgb Rayleigh scattering per km, w its scale height.
#define ATMOSPHERE_ROW_RAYLEIGH 1
// rgb aerosol scattering per km, w its scale height.
#define ATMOSPHERE_ROW_MIE_SCATTERING 2
// rgb aerosol absorption per km, w the aerosol phase's g.
#define ATMOSPHERE_ROW_MIE_ABSORPTION 3
// rgb ozone absorption per km, w the ozone layer's center height.
#define ATMOSPHERE_ROW_OZONE 4
// rgb ground albedo, w the ozone layer's half width.
#define ATMOSPHERE_ROW_GROUND 5
// xyz the sky's sun direction (raised near the horizon at twilight, LiftNearHorizon), w the cosine of the sun's
// angular radius.
#define ATMOSPHERE_ROW_SKY_SUN 6
// rgb sun illuminance, w multiple-scattering strength.
#define ATMOSPHERE_ROW_SUN_LIGHT 7
// xyz moon direction, w the produced marker (1234.5 on frames the feature produced).
#define ATMOSPHERE_ROW_MOON 8
// rgb moon illuminance, w the sky radiance scale (pi, times the sky brightness setting and the match to the game's
// ambient).
#define ATMOSPHERE_ROW_MOON_LIGHT 9
// x the share of the authored sky (ATMOSPHERE_ROW_AUTHORED w) that keeps its colours (1 unless CoveredSkyGrey), y cloud
// relighting, z sun glare scale, w star scale.
#define ATMOSPHERE_ROW_SKY_LOOK 10
// rgb night airglow radiance, w the camera's world z (km, unclamped): the fog's height reference.
#define ATMOSPHERE_ROW_AIRGLOW 11
// Height fog: x ground density sigma0 (per km), y the share a that does not fall off, z base height h0 (km), w inverse
// scale height 1/H (per km); density = sigma0 * (a + (1 - a) * exp(-(h - h0) / H)).
#define ATMOSPHERE_ROW_HEIGHT_FOG 12
// x fog single-scattering albedo, y fog phase g, z fog maximum opacity, w fog distance over the sky (km).
#define ATMOSPHERE_ROW_FOG_LOOK 13
// x aerial perspective distance (km), y 1 once the aerial volume and the ambient exist, z the volumetric range (km),
// w 1 while the froxel volume is valid.
#define ATMOSPHERE_ROW_VOLUMES 14
// rgb the weather's authored fog color (FO4 radiance), w the authored share: of the dome, the 2D cloud layers, the haze
// and the fog (the weathers that keep their layers, AuthoredBlend's, and without CloudDeckSky the covered weathers').
#define ATMOSPHERE_ROW_AUTHORED 15
// The cloud shadow map (FO4/Atmosphere/Clouds.hlsli): xy origin, z extent (absolute world units), w 1 while valid (not
// the 2D layers' map where a cloud deck replaces them, CloudDeckSky).
#define ATMOSPHERE_ROW_CLOUD_MAP 16
// x cloud shadow strength, y sky-matched fog share, z sky-matched haze share (FO4/Atmosphere/SkyFog.hlsli), w the fog
// density setting.
#define ATMOSPHERE_ROW_SHARES 17
// rgb the game's ambient (DALC mean over the six axes, FO4 radiance), w its share of the fog's ambient.
#define ATMOSPHERE_ROW_GAME_AMBIENT 18
// The fog's near veil: x optical depth (between y and y + 1 / z km from the camera), y its start (km), z one over its
// width (per km); w the stock fog's share outdoors (covered weathers; FO4/Atmosphere/Fog.hlsli StockShare).
#define ATMOSPHERE_ROW_VEIL 19
// x the visibility of the game's 2D cloud layers (the volumetric clouds and the cloud deck replace them); y the volumetric clouds' deck's
// mean density relative to their extinction, which their light rays go on through past their samples' reach. Under
// CloudDeckSky (0 without it): z and w the share of the sun's and the moon's beam that reaches the ground under the deck
// and its gaps, which the ground reflects onto the clouds' bases (CloudTraceCS.hlsl; features/Atmosphere/src/CloudDeck.h).
#define ATMOSPHERE_ROW_LAYERS 20
// xyz the drawn sun disc's direction (without the twilight lift), w its angular radius (radians).
#define ATMOSPHERE_ROW_SUN_DISC 21
// The sun and moon the sky draws itself (FO4/Atmosphere/Sky.hlsli Sun and Moon): x the sun disc's mean luminance and y
// the full texture moon's, above the atmosphere (FO4 units), z 1 while the sky draws them (outdoors), w reserved.
#define ATMOSPHERE_ROW_CELESTIAL 22
// x what Sky & Atmosphere's CloudLitSun did to the ground's sunlight, less 1 (0 off), for the fog it lights; y the share of
// the sky's diffuse light the cloud deck passes (features/Atmosphere/src/CloudDeck.h SkyTransmittance; 1 without the
// switch); z 1 while the cloud deck model runs (CloudDeckSky, outdoors; weather framework W3.2); w 1 while the fog's sky
// light is the model's, weighted by its phase function (ModelFog, outdoors; W3.3; FO4/Atmosphere/Deck.hlsli SkyLight). (The sun
// above the atmosphere is white: ATMOSPHERE_ROW_SUN_LIGHT carries its illuminance in every channel.)
#define ATMOSPHERE_ROW_LIGHT_SCALES 23
// The cloud deck (FO4/Atmosphere/Deck.hlsli, features/Atmosphere/src/CloudDeck.h): x the share of the sky its light model
// covers (CloudDeckSky, weather framework W3.2; 0 off, indoors and where the weather keeps its authored sky), y the
// volumetric clouds' deck's base and z its top (km, world z; with or without the switch), w its optical depth (0 off).
#define ATMOSPHERE_ROW_DECK 24
// How the deck passes the lights, per unit of their level irradiance above it: x the sun's beam unscattered, y scattered
// through; z and w the moon's.
#define ATMOSPHERE_ROW_DECK_LIGHT 25
// x and y the distances (km) over which the volumetric clouds fade into the sky behind them, where the dome takes the
// deck over; z the volumetric clouds' opacity (0 where they do not draw); w unused.
#define ATMOSPHERE_ROW_DECK_VIEW 26
// The fog layer (ModelFog, weather framework W3.3 step 4; FO4/Atmosphere/FogModel.hlsli): x its droplets' extinction per
// km (0 without one), y its depth above the camera (km), z the droplets' asymmetry, w its reach along the horizon (km).
#define ATMOSPHERE_ROW_FOG_LAYER 27
#define ATMOSPHERE_ROW_COUNT 28

#endif
