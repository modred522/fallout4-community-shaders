// Physically based 3D branching lightning bolt renderer (Stage A v4):
//   - Screen-space oriented capsule bounding quads + exact closed-form telescoping 1D line integrals of 2D kernels:
//       * Sharp incandescent plasma core: I7 = ∫ ds / (d_perp^2 + sigma^2 + s^2)^(7/2) -> radial 1/(1+(d/sigma)^2)^3
//       * Tight ionized corona sheath:    I5 = ∫ ds / (d_perp^2 + sigma^2 + s^2)^(5/2) -> radial 1/(1+(d/sigma)^2)^2
//       * Atmospheric Mie APSF halo:      I3 = ∫ ds / (d_perp^2 + sigma^2 + s^2)^(3/2) -> radial 1/(1+(d/sigma)^2)
//     Adjacent segments cancel identically at every vertex and sharp dielectric bend — mathematically immune to miter
//     folding, bowtie spikes, quad-edge cutoffs, and overdraw knots, with zero offscreen buffers and zero extra VRAM.
//   - Unified physical optics (Kim & Lin 2004 APSF; Orville 1968): trunk AND every branch generation share the EXACT
//     same viewport-angular atmospheric/lens PSF radii (corona & Mie halo), weighted strictly by physical 1D line
//     radiant flux (`rawCorePx * intensity`) so branches naturally glow with cohesive ionized blue bloom rather than
//     looking dry beside an over-bloomed trunk.
//   - Snappy 3-phase plasma dynamics (Rakov & Uman 2003; Mazur 1989): brisk stepped-leader / horizontal spider crawl,
//     upward return-stroke wave, subsequent dart zips, subtle storm-wind drift, and ultra-brief dying shimmer fade.

#include "FO4/Atmosphere/CloudHistory.hlsli"
#include "FO4/Atmosphere/Fog.hlsli"
#include "FO4/Depth.hlsli"
#include "FO4/FO4ShaderData.hlsli"
#include "FO4/ForwardPosition.hlsli"
#include "FO4/LinearSampler.hlsli"

cbuffer LightningBoltCB : register(b0)
{
	float4 BoltLight;     // rgb base plasma radiance (FO4 units, climate TOA sun anchored), w trunkPulse
	float4 BoltAnim;      // x branchPulse, y leaderProgress, z cloudBaseRelKm, w isCrawler (0 CG, 1 IC)
	float4 BoltViewport;  // xy viewport size (px), zw 1 / viewport size
	float4 BoltMotion;    // x elapsedSec, y returnWave [0..1], z dartProgress [0..1], w seedNorm [0..1]
};

struct BoltSegment
{
	float3 p0;
	float width0;
	float3 p1;
	float width1;
	float3 t0;
	float intensity0;
	float3 t1;
	float intensity1;
	float4 meta;  // x generation (0 trunk, 1 primary, 2 twig, 3 wisp), y progress0, z progress1, w groundLeg
};

#ifdef LIGHTNING_BOLT_VS
StructuredBuffer<BoltSegment> Segments : register(t0);
#endif

#ifdef LIGHTNING_BOLT_PS
Texture2D<float> SceneDepth : register(t0);
Texture2D<float4> CloudHistory : register(t1);
Texture2D<float2> CloudMask : register(t2);
#endif

struct VSOutput
{
	float4 Position : SV_Position;
	nointerpolation float4 SegScreen : TEXCOORD0;  // xy p0 (px), zw p1 (px)
	nointerpolation float4 SegP0 : TEXCOORD1;      // xyz pos0Km, w core0Px
	nointerpolation float4 SegP1 : TEXCOORD2;      // xyz pos1Km, w core1Px
	nointerpolation float4 SegProps : TEXCOORD3;   // x int0*aa0, y int1*aa1, z prog0, w prog1
	nointerpolation float4 SegMeta : TEXCOORD4;    // x gen, y isGroundLeg, z padPx, w rawInt0
	nointerpolation float SegRawInt1 : TEXCOORD5;  // rawInt1 (for branch tip retraction)
};

#ifdef LIGHTNING_BOLT_VS
// Subtle storm-wind channel drift + micro plasma quiver over the ~0.45 s flash. Depends solely on camera-relative
// endpoint position and progress (never segment tangent or branch generation) so trunk, primary forks and twigs stay
// bit-for-bit welded at every junction while pinned cleanly at cloud root & CG ground attachment.
float3 EvalLiveOffsetKm(float3 a_basePosKm, float a_progress, float a_elapsed, float a_seedPhase, float a_isCrawler)
{
	const float baseDistKm = max(length(a_basePosKm), 0.05);
	const float3 baseViewDir = a_basePosKm / baseDistKm;
	const float3 upRef = abs(baseViewDir.z) < 0.9 ? float3(0.0, 0.0, 1.0) : float3(1.0, 0.0, 0.0);
	const float3 swayRight = normalize(cross(baseViewDir, upRef));
	const float pinEnv = a_isCrawler < 0.5 ? sin(saturate(a_progress) * 3.14159265) : saturate(a_progress * 1.4);
	const float motionRamp = saturate(a_elapsed * 3.5);
	const float driftDir = sin(a_seedPhase) >= 0.0 ? 1.0 : -1.0;
	const float tremor = sin(a_progress * 23.0 + a_elapsed * 22.0 + a_seedPhase * 1.73);
	const float depthWave = cos(a_progress * 15.0 - a_elapsed * 14.0 + a_seedPhase * 1.31);
	// ~5-6 m subtle wind drift + micro-tremor at 4 km (estimate): alive without looking like an artificial sine wave.
	return swayRight * (0.0055 * pinEnv * motionRamp * (0.72 * driftDir + 0.28 * tremor)) +
	       baseViewDir * (0.0025 * pinEnv * motionRamp * depthWave);
}

VSOutput VS_LightningBolt(uint a_vertexId : SV_VertexID)
{
	const uint segIdx = a_vertexId / 6u;
	const uint corner = a_vertexId % 6u;
	// Two triangles per screen-space oriented capsule quad: (0,-1), (0,+1), (1,-1), (1,-1), (0,+1), (1,+1)
	const bool isEnd1 = (corner == 2u || corner == 3u || corner == 5u);
	const float side = (corner == 1u || corner == 4u || corner == 5u) ? 1.0 : -1.0;

	const BoltSegment seg = Segments[segIdx];
	const float elapsed = BoltMotion.x;
	const float seedPhase = BoltMotion.w * 62.83185;
	const float isCrawler = BoltAnim.w;
	const float gen = seg.meta.x;
	float prog0 = seg.meta.y;
	float prog1 = seg.meta.z;
	const float isGroundLeg = seg.meta.w;

	float3 pos0Km = seg.p0 + EvalLiveOffsetKm(seg.p0, prog0, elapsed, seedPhase, isCrawler);
	float3 pos1Km = seg.p1 + EvalLiveOffsetKm(seg.p1, prog1, elapsed, seedPhase, isCrawler);

	// Crisp current-driven channel width: slender probing leader (0.46x) -> sharp return-stroke arc (1.10x) -> cool.
	const float strokePulse = gen < 0.5 ? BoltLight.w : BoltAnim.x;
	const float retWave = BoltMotion.y;
	const float widthScale = isCrawler < 0.5 ? lerp(0.46, lerp(0.56, 1.10, pow(saturate(strokePulse), 0.70)), retWave) :
	                                           lerp(0.55, 1.05, pow(saturate(strokePulse), 0.75));
	float width0Km = seg.width0 * widthScale;
	float width1Km = seg.width1 * widthScale;
	float int0 = seg.intensity0;
	float int1 = seg.intensity1;

	const float unitsToKm = max(Atmosphere::CurrentFrame().unitsToKm, 1e-8);
	float4 clip0 = mul(FrameBuffer::CameraViewProj, float4(pos0Km / unitsToKm, 1.0));
	float4 clip1 = mul(FrameBuffer::CameraViewProj, float4(pos1Km / unitsToKm, 1.0));

	VSOutput o;
	o.SegScreen = 0.0;
	o.SegP0 = 0.0;
	o.SegP1 = 0.0;
	o.SegProps = 0.0;
	o.SegMeta = 0.0;
	o.SegRawInt1 = 0.0;

	// Exact homogeneous near-plane clipping so bolts overhead/behind camera never invert or explode screen bounds.
	static const float kNearW = 1e-3;
	if (clip0.w <= kNearW && clip1.w <= kNearW) {
		o.Position = float4(0.0, 0.0, -2.0, 1.0);
		return o;
	}
	if (clip0.w <= kNearW) {
		const float a = saturate((kNearW - clip0.w) / max(clip1.w - clip0.w, 1e-6));
		clip0 = lerp(clip0, clip1, a);
		pos0Km = lerp(pos0Km, pos1Km, a);
		width0Km = lerp(width0Km, width1Km, a);
		int0 = lerp(int0, int1, a);
		prog0 = lerp(prog0, prog1, a);
	} else if (clip1.w <= kNearW) {
		const float a = saturate((kNearW - clip1.w) / max(clip0.w - clip1.w, 1e-6));
		clip1 = lerp(clip1, clip0, a);
		pos1Km = lerp(pos1Km, pos0Km, a);
		width1Km = lerp(width1Km, width0Km, a);
		int1 = lerp(int1, int0, a);
		prog1 = lerp(prog1, prog0, a);
	}

	const float2 ndc0 = clip0.xy / clip0.w;
	const float2 ndc1 = clip1.xy / clip1.w;
	const float2 px0 = float2((ndc0.x * 0.5 + 0.5) * BoltViewport.x, (0.5 - ndc0.y * 0.5) * BoltViewport.y);
	const float2 px1 = float2((ndc1.x * 0.5 + 0.5) * BoltViewport.x, (0.5 - ndc1.y * 0.5) * BoltViewport.y);

	// Minimum screen-space core radius (~0.80 px) with energy-conserving AA attenuation. Note the exact identity
	// `corePx * aaScale == rawCorePx` for all positive widths, letting PS compute exact physical 1D line flux.
	const float invProjY = 1.0 / max(abs(FrameBuffer::CameraProj._22), 0.1);
	const float dist0Km = max(length(pos0Km), 0.05);
	const float dist1Km = max(length(pos1Km), 0.05);
	const float rawCore0Px = width0Km * (0.5 * BoltViewport.y / max(dist0Km * invProjY, 1e-4));
	const float rawCore1Px = width1Km * (0.5 * BoltViewport.y / max(dist1Km * invProjY, 1e-4));
	const float core0Px = max(rawCore0Px, 0.80);
	const float core1Px = max(rawCore1Px, 0.80);
	const float aa0 = saturate(rawCore0Px / core0Px);
	const float aa1 = saturate(rawCore1Px / core1Px);

	// Unified viewport-angular halo bounding radius (shared across trunk & branches so every branch carries the same
	// physical atmospheric Mie PSF without clipping its glow box or bloating trunk fillrate).
	const float pxScale = max(BoltViewport.y / 2160.0, 0.25);
	const float padPx = max(max(core0Px, core1Px) * 6.0, (gen < 1.5 ? 30.0 : 22.0) * pxScale);
	const float2 segVec = px1 - px0;
	const float segLenPx = length(segVec);
	const float2 axis = segLenPx > 1e-3 ? (segVec / segLenPx) : float2(1.0, 0.0);
	const float2 perp = float2(-axis.y, axis.x);
	const float along = isEnd1 ? (segLenPx + padPx) : (-padPx);
	const float2 cornerPx = px0 + axis * along + perp * (side * padPx);
	const float2 cornerNdc = float2(cornerPx.x * BoltViewport.z * 2.0 - 1.0, 1.0 - cornerPx.y * BoltViewport.w * 2.0);

	// Hardware depth testing is disabled; exact linear SceneDepth & volumetric cloud occlusion run in PS.
	o.Position = float4(cornerNdc, 0.5, 1.0);
	o.SegScreen = float4(px0, px1);
	o.SegP0 = float4(pos0Km, core0Px);
	o.SegP1 = float4(pos1Km, core1Px);
	o.SegProps = float4(int0 * aa0, int1 * aa1, prog0, prog1);
	o.SegMeta = float4(gen, isGroundLeg, padPx, saturate(int0));
	o.SegRawInt1 = saturate(int1);
	return o;
}
#endif

#ifdef LIGHTNING_BOLT_PS
// Exact telescoping 1D line integral of 2D razor-sharp plasma core kernel 1 / (r^2 + sigma^2)^(7/2) over [a_s0, a_s1],
// normalized so an infinite straight filament evaluates to 1.0 at centerline and 1/(1 + (d/sigma)^2)^3 radially.
float EvalLineI7(float a_dPerp, float a_s0, float a_s1, float a_sigma)
{
	const float s2 = max(a_sigma * a_sigma, 1e-4);
	const float r2 = a_dPerp * a_dPerp + s2;
	const float u0 = a_s0 * rsqrt(r2 + a_s0 * a_s0);
	const float u1 = a_s1 * rsqrt(r2 + a_s1 * a_s1);
	const float u0_2 = u0 * u0;
	const float u1_2 = u1 * u1;
	const float f0 = u0 * (1.0 - u0_2 * (2.0 / 3.0) + u0_2 * u0_2 * 0.2);
	const float f1 = u1 * (1.0 - u1_2 * (2.0 / 3.0) + u1_2 * u1_2 * 0.2);
	const float rat = s2 / r2;
	return max((15.0 / 16.0) * (rat * rat * rat) * (f1 - f0), 0.0);
}

// Exact telescoping 1D line integral of 2D ionized corona kernel 1 / (r^2 + sigma^2)^(5/2) over [a_s0, a_s1],
// normalized so an infinite straight filament evaluates to 1.0 at centerline and 1/(1 + (d/sigma)^2)^2 radially.
float EvalLineI5(float a_dPerp, float a_s0, float a_s1, float a_sigma)
{
	const float s2 = max(a_sigma * a_sigma, 1e-4);
	const float r2 = a_dPerp * a_dPerp + s2;
	const float u0 = a_s0 * rsqrt(r2 + a_s0 * a_s0);
	const float u1 = a_s1 * rsqrt(r2 + a_s1 * a_s1);
	const float f0 = u0 - (u0 * u0 * u0) * (1.0 / 3.0);
	const float f1 = u1 - (u1 * u1 * u1) * (1.0 / 3.0);
	const float rat = s2 / r2;
	return max(0.75 * rat * rat * (f1 - f0), 0.0);
}

// Exact telescoping 1D line integral of 2D atmospheric Mie PSF 1 / (r^2 + sigma^2)^(3/2) over [a_s0, a_s1],
// normalized so an infinite straight filament evaluates to 1.0 at centerline and 1/(1 + (d/sigma)^2) radially
// (matches Kim & Lin 2004 APSF falloff while telescoping seamlessly across micro-crinkle subdivisions).
float EvalLineI3(float a_dPerp, float a_s0, float a_s1, float a_sigma)
{
	const float s2 = max(a_sigma * a_sigma, 1e-4);
	const float r2 = a_dPerp * a_dPerp + s2;
	const float u0 = a_s0 * rsqrt(r2 + a_s0 * a_s0);
	const float u1 = a_s1 * rsqrt(r2 + a_s1 * a_s1);
	return max(0.5 * (s2 / r2) * (u1 - u0), 0.0);
}

float4 PS_LightningBolt(VSOutput a_in) : SV_Target
{
	const float2 pxA = a_in.SegScreen.xy;
	const float2 pxB = a_in.SegScreen.zw;
	const float2 segAB = pxB - pxA;
	const float segLenPx = length(segAB);
	if (segLenPx <= 1e-4)
		discard;

	const float2 axis = segAB / segLenPx;
	const float2 pa = a_in.Position.xy - pxA;
	const float s = dot(pa, axis);
	const float dPerp = pa.x * (-axis.y) + pa.y * axis.x;
	const float t = saturate(s / segLenPx);
	const float distSeg = length(pa - segAB * t);
	const float padPx = a_in.SegMeta.z;
	if (distSeg >= padPx)
		discard;

	const float3 relKm = lerp(a_in.SegP0.xyz, a_in.SegP1.xyz, t);
	const float corePx = lerp(a_in.SegP0.w, a_in.SegP1.w, t);
	const float segIntensity = lerp(a_in.SegProps.x, a_in.SegProps.y, t);
	const float progress = lerp(a_in.SegProps.z, a_in.SegProps.w, t);
	const float gen = a_in.SegMeta.x;
	const float isGroundLeg = a_in.SegMeta.y;
	const float rawInt = lerp(a_in.SegMeta.w, a_in.SegRawInt1, t);

	const float isCrawler = BoltAnim.w;
	const float elapsed = BoltMotion.x;
	const float retWave = BoltMotion.y;
	const float dartHead = BoltMotion.z;
	const float seedPhase = BoltMotion.w * 62.83185;

	// 1. Progressive stepped-leader / horizontal spider-crawler growth front + bright advancing tip corona.
	const float leaderHead = BoltAnim.y;
	const float leaderVis = smoothstep(progress - 0.032, progress + 0.006, leaderHead);
	if (leaderVis <= 1e-4)
		discard;
	const float propagating = saturate((0.995 - leaderHead) * 16.0);
	const float tipDist = (leaderHead - progress) / 0.042;
	const float tipSpark = propagating * exp(-tipDist * tipDist);

	// 2. Multi-phase stroke pulse:
	//    - CG Leader phase (retWave < 1): thin electric leader + bright upward return-stroke ionization front
	//      sweeping from ground (progress = 1) upward to cloud (progress = 0) right upon attachment.
	//    - Subsequent dart strokes (dartHead < 1): rapid cloud-to-ground zip along main ground trunk.
	//    - Dead-end side branches: flare at attachment, then cool faster and retract from tips toward fork roots.
	const float trunkPulse = BoltLight.w;
	const float branchPulse = BoltAnim.x;
	float strokePulse = gen < 0.5 ? trunkPulse : (gen < 1.5 ? branchPulse : branchPulse * saturate(branchPulse * 1.30));

	if (isCrawler < 0.5) {
		// Upward return-stroke ionization front right after attachment (sweeps progress 1 -> 0 over ~35 ms).
		if (retWave > 0.001 && retWave < 0.999) {
			const float waveFront = 1.0 - retWave;
			const float waveSurge = exp(-pow((progress - waveFront) / 0.14, 2.0));
			const float alreadySwept = smoothstep(waveFront - 0.08, waveFront + 0.08, progress);
			strokePulse *= lerp(0.55, 1.0, alreadySwept) + 0.65 * waveSurge;
		}
		// Subsequent dart-leader downward zip along connected main trunk on strokes #1, #2, ...
		if (gen < 0.5 && dartHead < 0.995) {
			const float dartVis = smoothstep(progress - 0.07, progress + 0.01, dartHead);
			const float dartTip = exp(-pow((dartHead - progress) / 0.055, 2.0));
			strokePulse *= lerp(0.30, 1.0, dartVis) + 0.45 * dartTip;
		}
		// Failed stepped-leader branches retract progressively from tips inward as they cool post-attachment.
		if (gen >= 0.5 && retWave > 0.5) {
			const float retractThresh = saturate((0.72 - branchPulse) * 1.15);
			const float tipRetract = smoothstep(retractThresh - 0.10, retractThresh + 0.18, rawInt);
			strokePulse *= tipRetract;
		}
	} else {
		// IC horizontal spider crawler: trailing channel behind the racing head dims gradually so the strike reads as
		// a living crawling discharge across the storm underside rather than a frozen crack.
		const float trailDist = max(leaderHead - progress, 0.0);
		const float crawlTrail = lerp(1.0, exp(-trailDist * 1.15), propagating * 0.55);
		strokePulse *= crawlTrail;
	}

	// Add bright ionized probing tip corona while the stepped leader / spider crawler is actively extending.
	strokePulse += tipSpark * 0.85;
	if (strokePulse <= 1e-4)
		discard;

	// 3. Live high-frequency electrical shimmer + ultra-brief subtle cooling whisper right before extinguishing.
	//    Avoids cutting bright inter-stroke channels into visible disconnected dashes (threshold lowered to 0.22
	//    with soft modulation only in the final ~25-35 ms dying tail).
	const float shimmer = 0.85 + 0.15 * sin(progress * 44.0 - elapsed * 96.0 + seedPhase);
	const float crackle = 0.90 + 0.10 * sin(progress * 103.0 + elapsed * 145.0 + seedPhase * 2.3);
	const float beadField = 0.50 + 0.28 * sin(progress * 33.0 + seedPhase * 1.9 + elapsed * 4.5) +
	                        0.22 * sin(progress * 79.0 - seedPhase * 3.1 - elapsed * 6.2);
	const float coolErode = saturate((0.22 - strokePulse) / 0.20) * (1.0 - propagating * 0.90);
	const float beadMask = lerp(1.0, smoothstep(coolErode - 0.16, coolErode + 0.24, beadField), smoothstep(0.0, 0.35, coolErode));
	const float dynamicMod = shimmer * crackle * beadMask;
	if (dynamicMod <= 1e-4)
		discard;

	const float2 uv = a_in.Position.xy * BoltViewport.zw;
	const float unitsToKm = Atmosphere::CurrentFrame().unitsToKm;
	const float boltDistKm = max(length(relKm), 0.05);
	const float3 viewRay = normalize(FrameBuffer::ViewToWorld(FO4Forward::Unproject(uv, 0.5)));

	// 4. Solid scene occlusion (terrain, distant mountains, trees, buildings, ocean horizon, first-person weapons).
	const float rawDepth = SceneDepth.Load(int3(a_in.Position.xy, 0));
	if (FO4Depth::IsFirstPerson(rawDepth))
		discard;
	float surfaceVis = 1.0;
	[branch] if (rawDepth < 1.0 - 64.0 / 16777215.0)
	{
		const float3 viewPos = FO4Forward::Unproject(uv, FO4Depth::ProjectionDepth(rawDepth, false));
		const float surfaceDistKm = length(viewPos) * unitsToKm;
		surfaceVis = saturate((surfaceDistKm - boltDistKm) / 0.03);
		if (surfaceVis <= 1e-4)
			discard;
	}

	// 5. Volumetric 3D cloud occlusion: foreground dark cumulonimbus billows naturally occlude upper bolt roots and
	//    horizontal cloud-underside crawlers (matching ref_cg_ocean.jpg).
	float cloudVis = 1.0;
	{
		const float cloudTrans = saturate(Atmosphere::SampleCloudHistory(CloudHistory, LinearSampler, viewRay).a);
		const float cloudDepthKm = max(Atmosphere::SampleCloudHistory(CloudMask, LinearSampler, viewRay).x, 0.0);
		const float behindCloud = smoothstep(-0.18, 0.35, boltDistKm - cloudDepthKm);
		cloudVis = lerp(1.0, cloudTrans, behindCloud);
		// Smoothly melt CG upper trunk into the cloud cavity even along thin cloud gaps.
		[branch] if (isCrawler < 0.5)
		{
			const float aboveBase = max(relKm.z - BoltAnim.z, 0.0);
			cloudVis *= exp(-aboveBase / 0.32);
		}
		if (cloudVis <= 1e-4)
			discard;
	}

	// 6. Atmospheric and storm fog extinction along the same Beer-Lambert path as VolumetricClouds (CloudTraceCS AirOver).
	float mediumTrans = 1.0;
	[branch] if (Atmosphere::FogActive())
		mediumTrans *= Atmosphere::Aerial(uv, boltDistKm).a;
	float fogTrans = 1.0;
	float3 unusedFog = 0.0;
	Atmosphere::SkyFogTo(viewRay, uv, true, boltDistKm, fogTrans, unusedFog);
	mediumTrans *= fogTrans;

	// 7. Three-lobe telescoping line-integral cross-section with ONE unified physical atmospheric/lens PSF shared across
	//    trunk AND every branch generation (Kim & Lin 2004 APSF; Orville 1968 continuum core vs ~25,000 K N II/O II).
	//    Exact radiometry: `corePx * segIntensity == rawCorePx * rawInt` is the physical 1D emitting cylinder radiant
	//    flux per unit length, so branches naturally radiate proportional ionized blue-violet corona + Mie scatter halo
	//    at the exact same angular PSF radius as the main trunk (zero branch-halo suppression).
	const float edgeT = distSeg / padPx;
	float edgeWin = saturate(1.0 - edgeT * edgeT);
	edgeWin *= edgeWin;
	const float s0 = -s;
	const float s1 = segLenPx - s;
	const float pxScale = max(BoltViewport.y / 2160.0, 0.25);
	const float sigmaCore = corePx * (0.64 + 0.14 * beadField);
	const float core = EvalLineI7(dPerp, s0, s1, sigmaCore) * segIntensity;
	// Physical line flux normalized to nominal 4K trunk scale (~1.35 px): linearly drives unified corona + Mie APSF.
	const float lineFlux = (corePx * segIntensity) / (1.35 * pxScale);
	const float sigmaCorona = max(corePx * 1.5, 3.6 * pxScale);
	const float sigmaApsf = 11.0 * pxScale;
	const float corona = (0.095 * lineFlux + 0.08 * tipSpark * segIntensity) * EvalLineI5(dPerp, s0, s1, sigmaCorona);
	const float apsf = (0.017 * lineFlux) * EvalLineI3(dPerp, s0, s1, sigmaApsf);
	// Continuum bremsstrahlung at peak core radiance desaturates toward white while unified corona/APSF scatter keeps
	// the cooler ~25,000 K N II / O II ionized electric-blue plasma spectrum from Simulation.h (zero authored color).
	const float localHeat = saturate(segIntensity * strokePulse);
	const float boltLuma = dot(BoltLight.rgb, float3(0.2126, 0.7152, 0.0722));
	const float3 coreRgb = lerp(BoltLight.rgb, boltLuma.xxx, 0.74 * sqrt(localHeat));
	// Subtle return-stroke attachment flare near CG ground/horizon contact.
	const float impactBoost = (isCrawler < 0.5 && isGroundLeg > 0.5 && retWave > 0.2) ? (1.0 + 0.35 * smoothstep(0.90, 1.0, progress)) : 1.0;
	const float3 radiance = (coreRgb * core + BoltLight.rgb * (corona + apsf)) *
	                        (edgeWin * strokePulse * leaderVis * dynamicMod * impactBoost * surfaceVis * cloudVis * mediumTrans);
	return float4(radiance, 0.0);
}
#endif
