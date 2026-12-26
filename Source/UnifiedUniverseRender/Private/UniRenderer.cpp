#include "UniRenderer.h"

#include "UnifiedUniverseRender.h"
#include "UniShaders.h"
#include "UniTravel.h"
#include "UniCompact.h"   // D-276: the disc's look

#include "GlobalShader.h"
#include "PipelineStateCache.h"
#include "RHIGPUReadback.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphUtils.h"
#include "RenderingThread.h"
#include "SceneView.h"
#include "ScreenPass.h"
#include "CommonRenderResources.h"
#include "RHIStaticStates.h"
#include "TextureResource.h"   // D-246: the blue noise
#include "HAL/IConsoleManager.h"
#include "Misc/EngineVersionComparison.h"
#include "HAL/PlatformProcess.h"
#include "Misc/ScopeLock.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"

#include <limits>

namespace
{
	/** D-299: a direction of the view (world axes) in the universe's axes. The world turns against
	 *  the universe by the frame's yaw about +Z (UniSpin.h: universal = yaw(world)), so every view
	 *  basis the universe's passes use, and every one kept for next frame's history, is turned by it:
	 *  the passes and their histories then work in the universe's axes alone. */
	FVector UniAxis(const FUniFrameData& F, const FVector& WorldDir)
	{
		return F.WorldYaw == 0.0 ? WorldDir : FQuat(FVector::UpVector, F.WorldYaw).RotateVector(WorldDir);
	}

	/** D-299: the turn from the universe's axes to the world's, as a matrix on the left of a
	 *  translated-world matrix (row vectors: p * M turns p by -yaw). */
	FMatrix UniToWorldMatrix(const FUniFrameData& F)
	{
		return F.WorldYaw == 0.0 ? FMatrix::Identity : FMatrix(FQuatRotationMatrix(FQuat(FVector::UpVector, -F.WorldYaw)));
	}
}

static TAutoConsoleVariable<float> CVarUniSpriteExtent(TEXT("uu.SpriteExtent"), 3.0f, TEXT("Sprite quad half size in Gaussian sigmas."), ECVF_RenderThreadSafe);
// D-156 sprite style: a pinpoint core plus a faint, capped halo (replaces uu.GlareGain).
static TAutoConsoleVariable<int32> CVarUniSpriteSplat(TEXT("uu.Sprite.Splat"), 1, TEXT("D-223: 1: plain point sprites (no halo, round, at the core size: nearly every star) are drawn by atomic adds into fixed-point buffers and one shared gather; the rest stay quads. 0: every sprite a quad (before D-223)."), ECVF_RenderThreadSafe);
static TAutoConsoleVariable<float> CVarUniSpriteCorePx(TEXT("uu.Sprite.CorePx"), UniHlsl::UNI_SPRITE_CORE_PX, TEXT("Core size of an unresolved sprite (Gaussian sigma, pixels). Brightness no longer enlarges it (D-156)."), ECVF_RenderThreadSafe);
static TAutoConsoleVariable<float> CVarUniSpriteSaturation(TEXT("uu.Sprite.Saturation"), UniHlsl::UNI_SPRITE_CORE_SAT, TEXT("Intensity (exposure units: 1 = a star at the exposure magnitude) where a sprite's core stops brightening. 0: physical (all light in the core, no halo; the engine's bloom does the glare)."), ECVF_RenderThreadSafe);
static TAutoConsoleVariable<float> CVarUniSpriteHaloGain(TEXT("uu.Sprite.HaloGain"), UniHlsl::UNI_SPRITE_HALO_GAIN, TEXT("Halo light per doubling of brightness over saturation, in units of the saturation level (0: no halo)."), ECVF_RenderThreadSafe);
static TAutoConsoleVariable<float> CVarUniSpriteHaloGrowth(TEXT("uu.Sprite.HaloGrowth"), UniHlsl::UNI_SPRITE_HALO_GROWTH_PX, TEXT("Halo size growth per doubling of brightness over saturation (pixels of Gaussian sigma)."), ECVF_RenderThreadSafe);
static TAutoConsoleVariable<float> CVarUniSpriteHaloChroma(TEXT("uu.Sprite.HaloChroma"), UniHlsl::UNI_SPRITE_HALO_CHROMA, TEXT("D-185: halo colour saturation x the star's (luminance kept; 1: the star's colour)."), ECVF_RenderThreadSafe);
static TAutoConsoleVariable<int32> CVarUniSpriteAtmosphere(TEXT("uu.Sprite.Atmosphere"), 1, TEXT("D-296: sprites pass through a planet's atmosphere as the scene behind it does (its clouds and air: the transmittance it composited), and fade where its sky is bright (uu.Sprite.SkyFadeStart / End). 0: drawn over it, as before."), ECVF_RenderThreadSafe);
static TAutoConsoleVariable<float> CVarUniSpriteSkyFadeStart(TEXT("uu.Sprite.SkyFadeStart"), 0.01f, TEXT("D-296: the atmosphere's sky brightness (its in-scattered light at the pixel, pre-exposed scene colour: 1 is about white) where the sprites start to fade (a twilight sky)."), ECVF_RenderThreadSafe);
static TAutoConsoleVariable<float> CVarUniSpriteSkyFadeEnd(TEXT("uu.Sprite.SkyFadeEnd"), 0.1f, TEXT("D-296: the sky brightness where the sprites are gone (a day sky)."), ECVF_RenderThreadSafe);
static TAutoConsoleVariable<float> CVarUniSpriteFloor(TEXT("uu.Sprite.Floor"), UniHlsl::UNI_SPRITE_FLOOR, TEXT("D-188: scene colour (pre-exposed) below which a sprite's quad may end: it reaches until its core and halo fall below this (3 to 8 sigmas)."), ECVF_RenderThreadSafe);
static TAutoConsoleVariable<float> CVarUniBhDiscKnee(TEXT("uu.Bh.DiscKnee"), UniHlsl::UNI_BH_DISC_KNEE, TEXT("D-274: a black hole's accretion disc up close: its light per pixel softened above this (exposure units: 1 = a star at the exposure magnitude), logarithmically (10x reads 2x, 1e8x reads 9x), colour kept, so its shape shows under bloom. Lower: dimmer. 0: physical (an active nucleus up close is billions of times the exposure). Render only, live."), ECVF_RenderThreadSafe);
// D-276: the accretion disc's look (render only, live; UniCore::FDiscLook).
static TAutoConsoleVariable<float> CVarUniBhDiscBrightness(TEXT("uu.Bh.DiscBrightness"), 1.0f, TEXT("D-276: the accretion disc's brightness relative to the exposure: its peak temperature shows this many exposure units a pixel (1 = a star at the exposure magnitude), whatever its physical light: what one thinks a black hole looks like. 0: physical (its nucleus's light; with uu.Bh.DiscKnee)."), ECVF_RenderThreadSafe);
static TAutoConsoleVariable<int32> CVarUniBhDiscVolume(TEXT("uu.Bh.DiscVolume"), 1, TEXT("D-276: the disc is a volume (a flared slab of rotating clouds the camera can fly through). 0: D-273's thin, smooth disc."), ECVF_RenderThreadSafe);
static TAutoConsoleVariable<float> CVarUniBhDiscThickness(TEXT("uu.Bh.DiscThickness"), 0.025f, TEXT("D-276: the volumetric disc's half-thickness over the radius (flared: thicker outwards). D-277: 0.025 (was 0.05)."), ECVF_RenderThreadSafe);
static TAutoConsoleVariable<float> CVarUniBhDiscOpacity(TEXT("uu.Bh.DiscOpacity"), 2.5f, TEXT("D-276: the disc's optical depth through its plane at mean density (lower: more of the sky shows through)."), ECVF_RenderThreadSafe);
static TAutoConsoleVariable<float> CVarUniBhDiscClouds(TEXT("uu.Bh.DiscClouds"), 0.85f, TEXT("D-276: 0..1: a smooth disc .. clumped clouds with gaps."), ECVF_RenderThreadSafe);
static TAutoConsoleVariable<float> CVarUniBhDiscBands(TEXT("uu.Bh.DiscBands"), 0.3f, TEXT("D-276: the contrast of the disc's bright and dim rings (0: none)."), ECVF_RenderThreadSafe);
static TAutoConsoleVariable<float> CVarUniBhDiscHeat(TEXT("uu.Bh.DiscHeat"), 0.35f, TEXT("D-276: the clouds' temperature contrast: hot blue-white knots among cooler orange gas (0: none)."), ECVF_RenderThreadSafe);
static TAutoConsoleVariable<float> CVarUniBhDiscSpiral(TEXT("uu.Bh.DiscSpiral"), 12.0f, TEXT("D-276: the clouds wound into log spirals (radians per e-fold of radius; 0: none). D-277: 4 (was 1.5); D-278: 12."), ECVF_RenderThreadSafe);
static TAutoConsoleVariable<float> CVarUniBhDiscErosion(TEXT("uu.Bh.DiscErosion"), 0.8f, TEXT("D-278: 0..1: a finer noise moving with the gas eats the clouds' thin edges, roughens the disc's top surface and its outer rim (0: smooth clouds, D-276's)."), ECVF_RenderThreadSafe);
static TAutoConsoleVariable<float> CVarUniBhDiscPeriod(TEXT("uu.Bh.DiscPeriod"), 8.0f, TEXT("D-276: seconds for one orbit of the disc's inner edge (outer gas slower, Keplerian). Art: physically hours to days. 0: still."), ECVF_RenderThreadSafe);
static TAutoConsoleVariable<float> CVarUniBhDiscCycle(TEXT("uu.Bh.DiscCycle"), 1.0f, TEXT("D-276: the clouds' life in inner orbits: two phases each wound by the rotation for this long, then reborn, cross-faded (longer: longer spiral streaks)."), ECVF_RenderThreadSafe);
static TAutoConsoleVariable<float> CVarUniBhDiscFalloff(TEXT("uu.Bh.DiscFalloff"), 0.35f, TEXT("D-276: how fast the disc dims with its temperature outwards (1: physical V band, the outer disc dark; lower: it glows)."), ECVF_RenderThreadSafe);
static TAutoConsoleVariable<int32> CVarUniBhDiscSamples(TEXT("uu.Bh.DiscSamples"), int32(UniHlsl::UNI_LENS_VOL_SAMPLES), TEXT("D-276: the volume samples a ray takes half a thickness apart before falling back to one a step (cost)."), ECVF_RenderThreadSafe);
static TAutoConsoleVariable<float> CVarUniWarpStreakFrames(TEXT("uu.Warp.StreakFrames"), 1.0f, TEXT("D-187: warp streak length in frames of motion (the camera's move only), at full warp."), ECVF_RenderThreadSafe);
static TAutoConsoleVariable<float> CVarUniWarpStreakMax(TEXT("uu.Warp.StreakMax"), 64.0f, TEXT("D-187: longest warp streak, pixels."), ECVF_RenderThreadSafe);
static TAutoConsoleVariable<float> CVarUniWarpArrival(TEXT("uu.Warp.Arrival"), 8.0f, TEXT("D-187: at warp, frames over which a new cell's objects fade in, streaking in from ahead (0: off)."), ECVF_RenderThreadSafe);
static TAutoConsoleVariable<float> CVarUniWarpArrivalStretch(TEXT("uu.Warp.ArrivalStretch"), 6.0f, TEXT("D-187: an arriving object's streak is 1 + this x (1 - arrival) times longer."), ECVF_RenderThreadSafe);
static TAutoConsoleVariable<float> CVarUniWarpAberration(TEXT("uu.Warp.Aberration"), 0.5f, TEXT("D-190: warp optics' effective speed (v/c) at full warp: the sky crowds towards the motion (0.5: the forward cone ~1.7x tighter). 0: none."), ECVF_RenderThreadSafe);
static TAutoConsoleVariable<float> CVarUniWarpDoppler(TEXT("uu.Warp.Doppler"), 1.0f, TEXT("D-190: Doppler colour strength at warp: blue ahead, red behind (luminance kept). 0: none."), ECVF_RenderThreadSafe);
static TAutoConsoleVariable<float> CVarUniWarpBeaming(TEXT("uu.Warp.Beaming"), 0.0f, TEXT("D-190: Doppler beaming exponent at warp (brighter ahead, dimmer behind). 0: light kept."), ECVF_RenderThreadSafe);

/** D-190: the warp optics for a frame: the camera's motion (unit) and the effective speed. */
static FVector4f WarpVelBetaOf(const FUniFrameData& F)
{
	const float Beta = FMath::Clamp(F.WarpAmount, 0.0f, 1.0f) * FMath::Clamp(CVarUniWarpAberration.GetValueOnRenderThread(), 0.0f, 0.9f);
	if (!F.bCameraStepValid) { return FVector4f(0.0f, 0.0f, 0.0f, 0.0f); }
	// D-199 (B-018): in double; FVector3f::Size() overflows past 6 pc a frame (UniCore::WarpMotion).
	float Vb[4];
	UniCore::WarpMotion(double(F.CameraStepCm.X), double(F.CameraStepCm.Y), double(F.CameraStepCm.Z), double(Beta), Vb);
	return FVector4f(Vb[0], Vb[1], Vb[2], Vb[3]);
}
/** D-230: the travel shift for a frame: the camera's motion (unit) and the ramped amount. */
static FVector4f ShiftVelAmountOf(const FUniFrameData& F)
{
	if (!F.bCameraStepValid || F.ShiftAmount == 0.0f) { return FVector4f(0.0f, 0.0f, 0.0f, 0.0f); }
	float Va[4];
	UniCore::ShiftMotion(double(F.CameraStepCm.X), double(F.CameraStepCm.Y), double(F.CameraStepCm.Z), double(F.ShiftAmount), Va);
	return FVector4f(Va[0], Va[1], Va[2], Va[3]);
}
static FVector4f WarpDopplerKQOf()
{
	return FVector4f(FMath::Clamp(CVarUniWarpDoppler.GetValueOnRenderThread(), 0.0f, 4.0f), FMath::Clamp(CVarUniWarpBeaming.GetValueOnRenderThread(), -4.0f, 4.0f), 0.0f, 0.0f);
}

static TAutoConsoleVariable<float> CVarUniSpriteHaloMax(TEXT("uu.Sprite.HaloMax"), UniHlsl::UNI_SPRITE_HALO_MAX_PX, TEXT("Largest halo of an unresolved sprite (Gaussian sigma, pixels)."), ECVF_RenderThreadSafe);
static TAutoConsoleVariable<int32> CVarUniVolumeTemporalClamp(TEXT("uu.VolumeTemporal.Clamp"), 1, TEXT("D-194: reprojected history is clamped into its fresh neighbours' range, loose at rest and tight once it moves (less ghosting at speed). 0: the D-184 luminance band."), ECVF_RenderThreadSafe);
static TAutoConsoleVariable<float> CVarUniVolumeTemporalTightPx(TEXT("uu.VolumeTemporal.TightPx"), 2.0f, TEXT("D-194: the motion (march pixels per frame) at which the history clamp is tight (no slack outside the fresh neighbours' range)."), ECVF_RenderThreadSafe);
static TAutoConsoleVariable<float> CVarUniVolumeTemporalMaxPx(TEXT("uu.VolumeTemporal.MaxMotionPx"), 8.0f, TEXT("D-194: beyond this motion (march pixels per frame) history is not used: the fresh neighbours are (blur instead of trails)."), ECVF_RenderThreadSafe);
static TAutoConsoleVariable<int32> CVarUniVolumeInterleave(TEXT("uu.VolumeInterleave"), 4, TEXT("D-208: most pixels per side of the temporal slicing's block: 4 marches 1 pixel in 16 a frame while the image is near still (under 0.1 march pixels a frame), 3 one in 9 under 0.5, otherwise 2 x 2 (one in 4, D-184). 2: always 2 x 2."), ECVF_RenderThreadSafe);
static TAutoConsoleVariable<int32> CVarUniVolumeTemporal(TEXT("uu.VolumeTemporal"), 1, TEXT("D-184: temporal slicing of the volume march: each frame marches one pixel of every 2 x 2 block and reprojects the rest from the previous frame (about a quarter of the march's cost). 0: march every pixel every frame. Off in the debug views."), ECVF_RenderThreadSafe);
static TAutoConsoleVariable<int32> CVarUniVolumeJitter(TEXT("uu.VolumeJitter"), 1, TEXT("D-240: the volume march's steps are jittered (each ray its own lattice phase, each sample a jittered point of its step, moving with each sample a pixel takes) and the temporal pass accumulates them, so structure finer than a step converges instead of showing the steps as slices about the camera. 0: every ray on the same unjittered steps (D-130)."), ECVF_RenderThreadSafe);
static TAutoConsoleVariable<float> CVarUniVolumeAccumulate(TEXT("uu.VolumeAccumulate"), 16.0f, TEXT("D-240: with uu.VolumeJitter, a fresh pixel blends into its clamped history over this many samples (the first ones evenly; a clamp that moves the history restarts it). 1: a fresh pixel replaces its history (D-184)."), ECVF_RenderThreadSafe);
static TAutoConsoleVariable<float> CVarUniVolumeTravelPixelScale(TEXT("uu.VolumeTravelPixelScale"), 0.35f, TEXT("D-198: the volume march's pixel budget (uu.VolumeMaxMarchPixels) at full travel speed (10 Mpc/s), as a fraction; it falls smoothly from 1 at 100 kpc/s. 1: no change with speed."), ECVF_RenderThreadSafe);
static TAutoConsoleVariable<int32> CVarUniVolumeMaxMarchPixels(TEXT("uu.VolumeMaxMarchPixels"), 262144, TEXT("D-196: the volume march is at most this many pixels (before temporal slicing): past it the march resolution drops below output / uu.VolumeDivisor, aspect kept. 0: no limit (half resolution on any viewport)."), ECVF_RenderThreadSafe);
static TAutoConsoleVariable<int32> CVarUniVolumeDivisor(TEXT("uu.VolumeDivisor"), 2, TEXT("Volume march resolution divisor (1 = full, 2 = half, 4 = quarter). D-246: with uu.VolumeResolve, uu.VolumeResolveDivisor instead."), ECVF_RenderThreadSafe);
static TAutoConsoleVariable<int32> CVarUniVolumeResolve(TEXT("uu.VolumeResolve"), 1, TEXT("D-246: CloudAtmosphere's resolve for the sliced march: every pixel blends the bilinear fill of the 4 x 4 fresh samples about it into its history, clamped to their mean +- gamma sigma (compressed radiance), with two ages; the march at uu.VolumeResolveDivisor (full resolution), its pixel budget x4. 0: D-240's reconstruct (min/max box, history between a pixel's own samples) at uu.VolumeDivisor."), ECVF_RenderThreadSafe);
static TAutoConsoleVariable<int32> CVarUniVolumeResolveDivisor(TEXT("uu.VolumeResolveDivisor"), 1, TEXT("D-246: with uu.VolumeResolve, the march resolution divisor (1 = full resolution, as CloudAtmosphere: one pixel in N x N marched a frame)."), ECVF_RenderThreadSafe);
static TAutoConsoleVariable<int32> CVarUniVolumeBeforeTSR(TEXT("uu.VolumeBeforeTSR"), 1, TEXT("D-246: the volume is composited before TSR (the BeforeDOF callback, ahead of CloudAtmosphere's: a higher view-extension priority), at the internal resolution, its rays on the view's jitter; TSR then accumulates it with the scene. The stars stay after TSR. 0: after TSR with the stars (D-124)."), ECVF_RenderThreadSafe);
static TAutoConsoleVariable<int32> CVarUniVolumeDenoise(TEXT("uu.VolumeDenoise"), 0, TEXT("D-251: with uu.VolumeResolve, a-trous passes over the resolved volume before the composite (SVGF's: each pixel's variance from its own samples, edges kept by luminance over that noise and by scene depth; steps 1, 2, 4, ...). The history keeps the unfiltered resolve. 0: off (measured: with uu.Nebula.StepRatio it adds little in nebulae and softens the disc; 1 at most)."), ECVF_RenderThreadSafe);
static TAutoConsoleVariable<float> CVarUniVolumeDenoiseSigma(TEXT("uu.VolumeDenoiseSigma"), 4.0f, TEXT("D-251: the denoise's edge stop: a neighbour this many standard deviations of the pixel's noise brighter or darker is mostly left out (larger: smoother, softer edges)."), ECVF_RenderThreadSafe);
static TAutoConsoleVariable<int32> CVarUniVolumeBlueNoise(TEXT("uu.VolumeBlueNoise"), 1, TEXT("D-246: the march's jitter draws come from the engine's blue-noise tile (FastBlueNoise_scalar_128x128x8, as CloudAtmosphere), moved per draw by the R2 sequence. 0: D-240's hashed draws."), ECVF_RenderThreadSafe);
static TAutoConsoleVariable<int32> CVarUniBackgroundSize(TEXT("uu.BackgroundSize"), 256, TEXT("Background direction-map face size (texels)."), ECVF_RenderThreadSafe);
static TAutoConsoleVariable<int32> CVarUniVolumeDebug(TEXT("uu.VolumeDebug"), 0, TEXT("Volume debug view (lesson #37): 0 off, 1 steps per ray (magenta = truncated), 2 coverage (R carriers, G supersampling, B truncated), 3 emission (log10 heat), 4 dust transmittance."), ECVF_RenderThreadSafe);
static TAutoConsoleVariable<float> CVarUniVolumeDebugLogLo(TEXT("uu.VolumeDebugLogLo"), 0.0f, TEXT("uu.VolumeDebug 3: log10 radiance mapped to the bottom of the heat ramp (the ramp spans 6 decades)."), ECVF_RenderThreadSafe);
static TAutoConsoleVariable<int32> CVarUniWebDebug(TEXT("uu.WebDebug"), 0, TEXT("D-169: the textured cosmic web in false colour (replaces the volume; sprites still drawn). 0 off, 1 channels (walls blue, filaments green, nodes red, void grey), 2 walls, 3 filaments, 4 nodes, 5 void (each over its own mean, heat ramp), 6 placement (the galaxy web's field as placement reads it)."), ECVF_RenderThreadSafe);
static TAutoConsoleVariable<float> CVarUniWebDebugDepth(TEXT("uu.WebDebugDepth"), 150.0f, TEXT("D-169: uu.WebDebug marches this far (Mpc). The tile is 200 Mpc; past it the web repeats."), ECVF_RenderThreadSafe);
static TAutoConsoleVariable<float> CVarUniWebDebugThreshold(TEXT("uu.WebDebugThreshold"), 2.0f, TEXT("D-169: uu.WebDebug shows density above this multiple of the mean (full strength 100x above it)."), ECVF_RenderThreadSafe);
static TAutoConsoleVariable<float> CVarUniWebDebugOpacity(TEXT("uu.WebDebugOpacity"), 0.3f, TEXT("D-169: uu.WebDebug opacity per texel at full strength (higher: only the nearest structure shows)."), ECVF_RenderThreadSafe);
static TAutoConsoleVariable<int32> CVarUniBackgroundMode(TEXT("uu.BackgroundMode"), 2, TEXT("D-166: how the background (the periodic web) is marched. 0: into the direction map (D-136/D-159), a few faces per frame. 1: per pixel with the local volume, every frame. 2: per pixel while the background is changing (travel), the map once it has been still for uu.BackgroundStillFrames."), ECVF_RenderThreadSafe);
// D-228: the far cache (UniCore/UniFarCache.h, Docs/VOLUMETRICS.md).
static TAutoConsoleVariable<int32> CVarUniVolumeFar(TEXT("uu.VolumeFar"), 1, TEXT("D-228: the far cache. While the camera is inside a galaxy and nearly still, the march stops at uu.VolumeFarStartPc and the light from there on comes from a six-face map refreshed face by face as the camera drifts (~0.4x the march at rest). 0: off (the whole march every frame, as before)."), ECVF_RenderThreadSafe);
static TAutoConsoleVariable<float> CVarUniVolumeFarStartPc(TEXT("uu.VolumeFarStartPc"), 2000.0f, TEXT("D-228: the far cache's split (pc): the march stops here, the map holds the rest. Farther: cheaper refreshes (the map lasts longer) but a costlier near march."), ECVF_RenderThreadSafe);
static TAutoConsoleVariable<int32> CVarUniVolumeFarSize(TEXT("uu.VolumeFarSize"), 0, TEXT("D-228: the far map's face size (texels). 0: as fine as the march at the view's centre (its pixels before the auto budget over tan(fov/2), in 64s, 128..1024)."), ECVF_RenderThreadSafe);
static TAutoConsoleVariable<int32> CVarUniVolumeFarFillFrames(TEXT("uu.VolumeFarFillFrames"), 8, TEXT("D-228: frames one face's re-march is spread over (one face in one frame costs ~3x the march: a spike)."), ECVF_RenderThreadSafe);
static TAutoConsoleVariable<int32> CVarUniVolumeFarOnFrames(TEXT("uu.VolumeFarOnFrames"), 30, TEXT("D-228: frames the camera must stay slow before the far cache is used."), ECVF_RenderThreadSafe);
static TAutoConsoleVariable<float> CVarUniVolumeFarOnMotion(TEXT("uu.VolumeFarOnMotion"), 0.02f, TEXT("D-228: the far cache comes on below this much parallax a frame at the split (map texels), held uu.VolumeFarOnFrames frames."), ECVF_RenderThreadSafe);
static TAutoConsoleVariable<float> CVarUniVolumeFarOffMotion(TEXT("uu.VolumeFarOffMotion"), 0.04f, TEXT("D-228: the far cache goes off above this much parallax a frame at the split (map texels): past ~0.06 its face refreshes cost more than they save."), ECVF_RenderThreadSafe);
static TAutoConsoleVariable<float> CVarUniVolumeFarDueTexels(TEXT("uu.VolumeFarDueTexels"), 0.3f, TEXT("D-228: a face in view is re-marched once the camera has moved this much parallax at the split (map texels) since it was marched."), ECVF_RenderThreadSafe);
static TAutoConsoleVariable<int32> CVarUniBackgroundPerPixelInside(TEXT("uu.BackgroundPerPixelInside"), 0, TEXT("D-224: 0: while the camera is inside a galaxy (or a cluster's or group's glow), the background stays on its direction map when travelling (per pixel it cost 7-10x the march: the hitch at some angles). 1: as before D-224 (per pixel there too)."), ECVF_RenderThreadSafe);
static TAutoConsoleVariable<int32> CVarUniBackgroundPerPixelInterval(TEXT("uu.BackgroundPerPixelInterval"), 0, TEXT("D-196: uu.BackgroundMode 2 marches the background per pixel only while it changes at least this often (frames between changes): fast travel. Slower changes refresh the direction map (cross-faded). 0: automatic, where a map refresh per change costs more than marching it per pixel."), ECVF_RenderThreadSafe);
static TAutoConsoleVariable<int32> CVarUniBackgroundStillFrames(TEXT("uu.BackgroundStillFrames"), 30, TEXT("D-166: uu.BackgroundMode 2 switches to the direction map after this many frames without a background change."), ECVF_RenderThreadSafe);
static TAutoConsoleVariable<int32> CVarUniBackgroundFaces(TEXT("uu.BackgroundFacesPerFrame"), 2, TEXT("Background map faces marched per frame during a refresh (1..6; D-159: a refresh is always all six faces from one snapshot, cross-faded in)."), ECVF_RenderThreadSafe);

namespace
{
	FIntVector WrappedGroups(uint32 Count, uint32& OutGroupsX)
	{
		// Lesson #23: at most 65,535 groups per dimension; wrap into 2D.
#if UE_VERSION_OLDER_THAN(5, 3, 0)
		const int32 MaxX = FMath::Max(int32(GRHIMaxDispatchThreadGroupsPerDimension.X), 1);
#else
		const int32 MaxX = FMath::Max(GRHIGlobals.MaxDispatchThreadGroupsPerDimension.X, 1);
#endif
		const int32 X = FMath::Clamp(int32(Count), 1, MaxX);
		const int32 Y = FMath::DivideAndRoundUp(FMath::Max(int32(Count), 1), X);
		OutGroupsX = uint32(X);
		return FIntVector(X, Y, 1);
	}

	template <typename T>
	FRDGBufferRef UploadStructured(FRDGBuilder& GraphBuilder, const TCHAR* Name, const TArray<T>& Data)
	{
		// Never zero-sized: a one-element dummy keeps the SRV valid for an empty batch.
		static const T Zero{};
		const T* Ptr = Data.Num() ? Data.GetData() : &Zero;
		const uint32 Num = FMath::Max(Data.Num(), 1);
		return CreateStructuredBuffer(GraphBuilder, Name, sizeof(T), Num, Ptr, uint64(Num) * sizeof(T), ERDGInitialDataFlags::None);
	}
}

// =============================================================================================
// FUniRenderer
// =============================================================================================

/** D-252: the nebula grid's counters read back (free slots and overflows per level, uu.Perf). */
struct FUniRenderer::FNebGridReadbackRT
{
	TUniquePtr<FRHIGPUBufferReadback> Counters;
	bool bPending = false;
};

struct FUniRenderer::FPromoteReadback
{
	TUniquePtr<FRHIGPUBufferReadback> Count;
	TUniquePtr<FRHIGPUBufferReadback> Args;   // D-157: the sprite draw args (instance count = sprites drawn)
	bool bPending = false;
};

struct FUniRenderer::FActivateReadback
{
	TUniquePtr<FRHIGPUBufferReadback> Count;
	TUniquePtr<FRHIGPUBufferReadback> Index;
	TUniquePtr<FRHIGPUBufferReadback> Records;
	uint64 FrameNumber = 0;
	bool bPending = false;
};

// D-193: a pick's result words (UniQuery.usf OutPickResult), and a resident query's count,
// hits and records, with the request they answer.
struct FUniRenderer::FPickReadback
{
	TUniquePtr<FRHIGPUBufferReadback> Result;
	uint64 FrameNumber = 0;
	int32 RequestId = 0;
	bool bPending = false;
};

struct FUniRenderer::FQueryReadback
{
	TUniquePtr<FRHIGPUBufferReadback> Count;
	TUniquePtr<FRHIGPUBufferReadback> Hits;
	TUniquePtr<FRHIGPUBufferReadback> Records;
	uint64 FrameNumber = 0;
	int32 RequestId = 0;
	uint32 MaxResults = 0;
	bool bPending = false;
};

void FUniRenderer::DrainPicks_GameThread(TArray<FUniPickReadback>& Out)
{
	check(IsInGameThread());
	FScopeLock Lock(&ApiLock);
	Out.Append(PicksReady);
	PicksReady.Reset();
}

void FUniRenderer::DrainQueries_GameThread(TArray<FUniQueryReadback>& Out)
{
	check(IsInGameThread());
	FScopeLock Lock(&ApiLock);
	Out.Append(MoveTemp(QueriesReady));
	QueriesReady.Reset();
}

void FUniRenderer::CollectApiReadbacks_RenderThread()
{
	// Finished readbacks only; never waited on (lesson #24).
	for (const TSharedPtr<FPickReadback>& R : PickRing)
	{
		if (!R->bPending || !R->Result->IsReady()) { continue; }
		const uint32* W = static_cast<const uint32*>(R->Result->Lock(UniGpuLayout::PickResultWords * sizeof(uint32)));
		FUniPickReadback P;
		P.FrameNumber = R->FrameNumber;
		P.RequestId = R->RequestId;
		if (W)
		{
			P.bFound = W[0] != 0u;
			P.CellIndex = W[2];
			P.Slot = W[3];
			P.Score = FMath::Max(0.0f, *reinterpret_cast<const float*>(&W[4]));
			for (int32 I = 0; I < 4; ++I) { P.Record.A[I] = W[8 + I]; P.Record.B[I] = W[12 + I]; }
		}
		R->Result->Unlock();
		R->bPending = false;
		FScopeLock Lock(&ApiLock);
		PicksReady.Add(P);
		if (PicksReady.Num() > 64) { PicksReady.RemoveAt(0, PicksReady.Num() - 64); }
	}
	for (const TSharedPtr<FQueryReadback>& R : QueryRing)
	{
		if (!R->bPending || !R->Count->IsReady() || !R->Hits->IsReady() || !R->Records->IsReady()) { continue; }
		const uint32* CountPtr = static_cast<const uint32*>(R->Count->Lock(sizeof(uint32)));
		const uint32 Total = CountPtr ? *CountPtr : 0u;
		R->Count->Unlock();
		FUniQueryReadback Q;
		Q.FrameNumber = R->FrameNumber;
		Q.RequestId = R->RequestId;
		Q.Total = Total;
		const uint32 N = FMath::Min(Total, R->MaxResults);
		if (N > 0)
		{
			const FUintVector4* H = static_cast<const FUintVector4*>(R->Hits->Lock(N * sizeof(FUintVector4)));
			TArray<FUintVector4> HitCopy;
			HitCopy.Append(H, int32(N));
			R->Hits->Unlock();
			const UniCore::FObjectGPU* Rec = static_cast<const UniCore::FObjectGPU*>(R->Records->Lock(N * UniGpuLayout::ObjectBytes));
			Q.Hits.Reserve(int32(N));
			for (uint32 I = 0; I < N; ++I)
			{
				UniCore::FQueryHit Hit;
				Hit.CellIndex = HitCopy[int32(I)].X;
				Hit.Slot = HitCopy[int32(I)].Y;
				const uint32 Bits = HitCopy[int32(I)].Z;
				Hit.DistanceCm = *reinterpret_cast<const float*>(&Bits);
				Hit.Record = Rec[I];
				Q.Hits.Add(Hit);
			}
			R->Records->Unlock();
		}
		R->bPending = false;
		FScopeLock Lock(&ApiLock);
		QueriesReady.Add(MoveTemp(Q));
		if (QueriesReady.Num() > 16) { QueriesReady.RemoveAt(0, QueriesReady.Num() - 16); }
	}
}

void FUniRenderer::AddQuery_RenderThread(FRDGBuilder& GraphBuilder, const FUniFrameData& F, ERHIFeatureLevel::Type FeatureLevel, FRDGBufferRef CellBuf, FRDGBufferRef PoolBuf)
{
	if (QueryRing.Num() == 0) { for (int32 I = 0; I < 3; ++I) { QueryRing.Add(MakeShared<FQueryReadback>()); } }
	TSharedPtr<FQueryReadback> Slot;
	for (const TSharedPtr<FQueryReadback>& R : QueryRing) { if (!R->bPending) { Slot = R; break; } }
	if (!Slot.IsValid()) { return; }   // all in flight: the request is dropped (the subsystem times it out and resends)
	const uint32 MaxResults = FMath::Clamp(F.QueryMaxResults, 1u, UniGpuLayout::MaxQueryResults);
	FRDGBufferDesc MinDesc = FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), 1);
	FRDGBufferRef MinBuf = GraphBuilder.CreateBuffer(MinDesc, TEXT("UniQueryMin"));
	FRDGBufferRef MinDummy = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), 1), TEXT("UniQueryMinDummy"));
	FRDGBufferDesc HitDesc = FRDGBufferDesc::CreateStructuredDesc(sizeof(FUintVector4), MaxResults);
	HitDesc.Usage |= EBufferUsageFlags::SourceCopy;
	FRDGBufferRef HitBuf = GraphBuilder.CreateBuffer(HitDesc, TEXT("UniQueryHits"));
	FRDGBufferDesc RecDesc = FRDGBufferDesc::CreateStructuredDesc(UniGpuLayout::ObjectBytes, MaxResults);
	RecDesc.Usage |= EBufferUsageFlags::SourceCopy;
	FRDGBufferRef RecBuf = GraphBuilder.CreateBuffer(RecDesc, TEXT("UniQueryRecords"));
	FRDGBufferDesc CountDesc = FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), 1);
	CountDesc.Usage |= EBufferUsageFlags::SourceCopy;
	FRDGBufferRef CountBuf = GraphBuilder.CreateBuffer(CountDesc, TEXT("UniQueryCount"));
	AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(MinBuf), 0xFFFFFFFFu);
	AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(MinDummy), 0xFFFFFFFFu);
	AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(HitBuf), 0u);
	AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(RecBuf), 0u);
	AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(CountBuf), 0u);
	uint32 GroupsX = 1;
	const FIntVector Groups = WrappedGroups(uint32(F.Cells.Num()), GroupsX);
	TShaderMapRef<FUniQueryCS> CS(GetGlobalShaderMap(FeatureLevel));
	const bool bNearest = F.QueryMode == UniHlsl::UNI_QUERY_MODE_NEAREST;
	for (int32 Pass = 0; Pass < (bNearest ? 2 : 1); ++Pass)
	{
		FUniQueryCS::FParameters* P = GraphBuilder.AllocParameters<FUniQueryCS::FParameters>();
		P->InCells = GraphBuilder.CreateSRV(CellBuf);
		P->InPool = GraphBuilder.CreateSRV(PoolBuf);
		// Mode 2 reads the minimum the mode-1 pass wrote; a buffer is never bound both ways in one pass.
		P->OutQueryMin = GraphBuilder.CreateUAV(Pass == 1 ? MinDummy : MinBuf);
		P->InQueryMin = GraphBuilder.CreateSRV(Pass == 1 ? MinBuf : MinDummy);
		P->OutQueryHits = GraphBuilder.CreateUAV(HitBuf);
		P->OutQueryRecords = GraphBuilder.CreateUAV(RecBuf);
		P->OutQueryCount = GraphBuilder.CreateUAV(CountBuf);
		P->NumCells = uint32(F.Cells.Num());
		P->DispatchGroupsX = GroupsX;
		P->QueryMode = bNearest ? (Pass == 0 ? 1u : 2u) : 0u;
		P->QueryDeltaX = F.QueryDelta[0];
		P->QueryDeltaY = F.QueryDelta[1];
		P->QueryDeltaZ = F.QueryDelta[2];
		P->QueryRadius = F.QueryRadiusCm;
		P->QueryArchMask = F.QueryArchMask;
		P->QueryMaxAbsMag = F.QueryMaxAbsMag;
		P->QueryMaxResults = MaxResults;
		FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("Uni.Query %s", bNearest ? (Pass == 0 ? TEXT("nearest (min)") : TEXT("nearest (select)")) : TEXT("sphere")), CS, P, Groups);
	}
	if (!Slot->Count.IsValid())
	{
		Slot->Count = MakeUnique<FRHIGPUBufferReadback>(TEXT("UniQueryCountReadback"));
		Slot->Hits = MakeUnique<FRHIGPUBufferReadback>(TEXT("UniQueryHitsReadback"));
		Slot->Records = MakeUnique<FRHIGPUBufferReadback>(TEXT("UniQueryRecordsReadback"));
	}
	AddEnqueueCopyPass(GraphBuilder, Slot->Count.Get(), CountBuf, sizeof(uint32));
	AddEnqueueCopyPass(GraphBuilder, Slot->Hits.Get(), HitBuf, MaxResults * sizeof(FUintVector4));
	AddEnqueueCopyPass(GraphBuilder, Slot->Records.Get(), RecBuf, MaxResults * UniGpuLayout::ObjectBytes);
	Slot->FrameNumber = F.FrameNumber;
	Slot->RequestId = F.QueryRequestId;
	Slot->MaxResults = MaxResults;
	Slot->bPending = true;
}

uint32 FUniRenderer::DynamicPoolBase() { return UniGpuLayout::DynamicPoolBase; }
uint32 FUniRenderer::DynamicPoolSlots() { return UniGpuLayout::DynamicPoolSlots; }
uint32 FUniRenderer::MaxQueryResults() { return UniGpuLayout::MaxQueryResults; }

void FUniRenderer::DrainActivations_GameThread(TArray<FUniActivation>& Out)
{
	check(IsInGameThread());
	FScopeLock Lock(&ActivationLock);
	Out.Append(ActivationsReady);
	ActivationsReady.Reset();
}

FUniRenderer& FUniRenderer::Get()
{
	static FUniRenderer Instance;
	return Instance;
}

bool FUniRenderer::ShadersEnabled()
{
	return UniShadersEnabled();
}

namespace
{
	FCriticalSection GUniAtmosphereQueryLock;
	FUniRenderer::FAtmosphereQuery GUniAtmosphereQuery;

	/** D-296: the atmosphere's output for this view in this graph (render thread). */
	bool QueryAtmosphere(const FRDGBuilder& GraphBuilder, const FSceneView& View, FRDGTextureRef& OutColor, FRDGTextureRef& OutTint, FIntRect& OutRect)
	{
		FUniRenderer::FAtmosphereQuery Query;
		{
			FScopeLock Lock(&GUniAtmosphereQueryLock);
			Query = GUniAtmosphereQuery;
		}
		return Query && Query(GraphBuilder, View, OutColor, OutTint, OutRect) && OutColor && OutTint && OutRect.Area() > 0;
	}
}

void FUniRenderer::SetAtmosphereQuery(FAtmosphereQuery Query)
{
	FScopeLock Lock(&GUniAtmosphereQueryLock);
	GUniAtmosphereQuery = MoveTemp(Query);
}

bool FUniRenderer::ReadbackPoolBlocking_GameThread(TArray<UniCore::FObjectGPU>& Out, uint32 Num, double TimeoutSeconds)
{
	check(IsInGameThread());
	Out.Reset();
	if (!UniShadersEnabled() || Num == 0) { return Num == 0; }
	Num = FMath::Min(Num, UniGpuLayout::PoolCapacity);
	// Allocated on the calling thread (lesson #24); shared so the render commands keep it alive.
	TSharedRef<FRHIGPUBufferReadback, ESPMode::ThreadSafe> Rb = MakeShared<FRHIGPUBufferReadback, ESPMode::ThreadSafe>(TEXT("UniPoolParityReadback"));
	ENQUEUE_RENDER_COMMAND(UniPoolReadback)([Rb, Num](FRHICommandListImmediate& RHICmdList)
	{
		FRDGBuilder GraphBuilder(RHICmdList);
		FRDGBufferRef PoolBuf = FUniRenderer::Get().RegisterPool_RenderThread(GraphBuilder);
		AddEnqueueCopyPass(GraphBuilder, &Rb.Get(), PoolBuf, Num * UniGpuLayout::ObjectBytes);
		GraphBuilder.Execute();
	});
	const double Start = FPlatformTime::Seconds();
	std::atomic<bool> bReady{ false };
	while (!bReady.load() && FPlatformTime::Seconds() - Start < TimeoutSeconds)
	{
		ENQUEUE_RENDER_COMMAND(UniPoolReadbackPoll)([Rb, &bReady](FRHICommandListImmediate&) { bReady = Rb->IsReady(); });
		FlushRenderingCommands();
		if (!bReady.load()) { FPlatformProcess::Sleep(0.01f); }
	}
	if (!bReady.load()) { return false; }
	Out.SetNumUninitialized(int32(Num));
	UniCore::FObjectGPU* Dst = Out.GetData();
	ENQUEUE_RENDER_COMMAND(UniPoolReadbackCopy)([Rb, Dst, Num](FRHICommandListImmediate&)
	{
		const void* Src = Rb->Lock(Num * UniGpuLayout::ObjectBytes);   // render thread only (lesson #24)
		FMemory::Memcpy(Dst, Src, Num * UniGpuLayout::ObjectBytes);
		Rb->Unlock();
	});
	FlushRenderingCommands();
	return true;
}

void FUniRenderer::SetFrame_GameThread(FUniFrameData&& Data)
{
	check(IsInGameThread());
	// One payload, moved once into a shared holder, captured by value (lesson #25).
	TSharedRef<FUniFrameData, ESPMode::ThreadSafe> Payload = MakeShared<FUniFrameData, ESPMode::ThreadSafe>(MoveTemp(Data));
	ENQUEUE_RENDER_COMMAND(UniSetFrame)([Payload](FRHICommandListImmediate& RHICmdList)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(Uni_SetFrame_RT);
		FUniRenderer::Get().QueueGalaxyMap_RenderThread(*Payload);     // D-212
		FUniRenderer::Get().BakeGalaxyMaps_RenderThread(RHICmdList);   // D-214: every frame, whatever renders
		FUniRenderer::Get().RenderFrame = MoveTemp(*Payload);   // the payload is not used again: move, not copy
	});
}

void FUniRenderer::SetTables_GameThread(TArray<UniCore::FSliceGPU> Slices, TArray<float> Lut)
{
	check(IsInGameThread());
	struct FTables { TArray<UniCore::FSliceGPU> Slices; TArray<float> Lut; };
	TSharedRef<FTables, ESPMode::ThreadSafe> Payload = MakeShared<FTables, ESPMode::ThreadSafe>();
	Payload->Slices = MoveTemp(Slices);
	Payload->Lut = MoveTemp(Lut);
	ENQUEUE_RENDER_COMMAND(UniSetTables)([Payload](FRHICommandListImmediate&)
	{
		FUniRenderer& R = FUniRenderer::Get();
		R.SlicesRT = Payload->Slices;
		R.LutRT = Payload->Lut;
		R.bTablesDirty = true;
	});
}

void FUniRenderer::SetWebTexture_GameThread(uint32 Size, TArray<TArray<FUintVector2>> Mips)
{
	check(IsInGameThread());
	struct FWeb { uint32 Size = 0; TArray<TArray<FUintVector2>> Mips; };
	TSharedRef<FWeb, ESPMode::ThreadSafe> Payload = MakeShared<FWeb, ESPMode::ThreadSafe>();
	Payload->Size = Size;
	Payload->Mips = MoveTemp(Mips);
	ENQUEUE_RENDER_COMMAND(UniSetWebTexture)([Payload](FRHICommandListImmediate&)
	{
		FUniRenderer& R = FUniRenderer::Get();
		R.WebSizeRT = Payload->Size;
		R.WebMipsRT = MoveTemp(Payload->Mips);
		R.bWebDirty = true;
	});
}

FRDGTextureRef FUniRenderer::RegisterWebTexture_RenderThread(FRDGBuilder& GraphBuilder)
{
	check(IsInRenderingThread());
	// One mip from a buffer of packed half texels (UniWebTexUpload.usf).
	auto Upload = [&GraphBuilder](FRDGTextureRef Tex, int32 Mip, uint32 MipSize, const TArray<FUintVector2>& Texels)
	{
		FUniWebTexUploadCS::FParameters* P = GraphBuilder.AllocParameters<FUniWebTexUploadCS::FParameters>();
		P->InTexels = GraphBuilder.CreateSRV(UploadStructured(GraphBuilder, TEXT("UniWebTexels"), Texels));
		P->OutMip = GraphBuilder.CreateUAV(FRDGTextureUAVDesc(Tex, uint8(Mip)));
		P->MipSize = MipSize;
		const int32 G = FMath::DivideAndRoundUp(int32(MipSize), 4);
		TShaderMapRef<FUniWebTexUploadCS> CS(GetGlobalShaderMap(GMaxRHIFeatureLevel));
		FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("Uni.WebTexture.Upload mip %d (%u^3)", Mip, MipSize), CS, P, FIntVector(G, G, G));
	};
	if (bWebDirty)
	{
		bWebDirty = false;
		WebTexture.SafeRelease();
		if (WebSizeRT > 0u && WebMipsRT.Num() > 0)
		{
			const FRDGTextureDesc Desc = FRDGTextureDesc::Create3D(FIntVector(int32(WebSizeRT)), PF_FloatRGBA, FClearValueBinding::Black,
				TexCreate_ShaderResource | TexCreate_UAV, uint8(WebMipsRT.Num()));
			FRDGTextureRef Tex = GraphBuilder.CreateTexture(Desc, TEXT("UniWebTexture"));
			for (int32 M = 0; M < WebMipsRT.Num(); ++M)
			{
				const uint32 S = FMath::Max(WebSizeRT >> M, 1u);
				if (uint64(WebMipsRT[M].Num()) != uint64(S) * S * S) { UE_LOG(LogTemp, Error, TEXT("UnifiedUniverse: web texture mip %d has %d texels, expected %u^3"), M, WebMipsRT[M].Num(), S); continue; }
				Upload(Tex, M, S, WebMipsRT[M]);   // UploadStructured copies the texels into the graph
			}
			WebMipsRT.Empty();
			WebTexture = GraphBuilder.ConvertToExternalTexture(Tex);
			return Tex;
		}
		WebMipsRT.Empty();
	}
	if (WebTexture.IsValid()) { return GraphBuilder.RegisterExternalTexture(WebTexture, TEXT("UniWebTexture")); }
	return RegisterNanDummy_RenderThread(GraphBuilder);
}

/** One mip of a field texture from a buffer of packed half texels (UniWebTexUpload.usf). */
static void UniUploadFieldMip(FRDGBuilder& GraphBuilder, FRDGTextureRef Tex, int32 Mip, uint32 MipSize, const TArray<FUintVector2>& Texels)
{
	FUniWebTexUploadCS::FParameters* P = GraphBuilder.AllocParameters<FUniWebTexUploadCS::FParameters>();
	P->InTexels = GraphBuilder.CreateSRV(UploadStructured(GraphBuilder, TEXT("UniFieldTexels"), Texels));
	P->OutMip = GraphBuilder.CreateUAV(FRDGTextureUAVDesc(Tex, uint8(Mip)));
	P->MipSize = MipSize;
	const int32 G = FMath::DivideAndRoundUp(int32(MipSize), 4);
	TShaderMapRef<FUniWebTexUploadCS> CS(GetGlobalShaderMap(GMaxRHIFeatureLevel));
	FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("Uni.FieldTexture.Upload mip %d (%u^3)", Mip, MipSize), CS, P, FIntVector(G, G, G));
}

FRDGTextureRef FUniRenderer::RegisterNanDummy_RenderThread(FRDGBuilder& GraphBuilder)
{
	check(IsInRenderingThread());
	if (!WebDummy.IsValid())
	{
		// Fail closed: a field texture sampled without its texture reads NaN (nothing passes a
		// density test), never a plausible value (lesson #1).
		FRDGTextureRef D = GraphBuilder.CreateTexture(FRDGTextureDesc::Create3D(FIntVector(1, 1, 1), PF_FloatRGBA, FClearValueBinding::Black, TexCreate_ShaderResource | TexCreate_UAV, 1), TEXT("UniWebTextureDummy"));
		TArray<FUintVector2> Nan;
		Nan.Add(FUintVector2(0x7E007E00u, 0x7E007E00u));   // four half quiet NaNs
		UniUploadFieldMip(GraphBuilder, D, 0, 1u, Nan);
		WebDummy = GraphBuilder.ConvertToExternalTexture(D);
		return D;
	}
	return GraphBuilder.RegisterExternalTexture(WebDummy, TEXT("UniWebTextureDummy"));
}

void FUniRenderer::SetGalaxyTexture_GameThread(int32 Slot, uint32 Size, TArray<TArray<FUintVector2>> Mips)
{
	check(IsInGameThread());
	if (Slot < 0 || Slot >= GalaxyTextureSlots) { return; }
	struct FGal { int32 Slot = 0; uint32 Size = 0; TArray<TArray<FUintVector2>> Mips; };
	TSharedRef<FGal, ESPMode::ThreadSafe> Payload = MakeShared<FGal, ESPMode::ThreadSafe>();
	Payload->Slot = Slot;
	Payload->Size = Size;
	Payload->Mips = MoveTemp(Mips);
	ENQUEUE_RENDER_COMMAND(UniSetGalaxyTexture)([Payload](FRHICommandListImmediate&)
	{
		FUniRenderer& R = FUniRenderer::Get();
		R.GalSizeRT[Payload->Slot] = Payload->Size;
		R.GalMipsRT[Payload->Slot] = MoveTemp(Payload->Mips);
		R.bGalDirty[Payload->Slot] = true;
	});
}

void FUniRenderer::SetGalaxyShapeTune_GameThread(const FVector4f& Tune)
{
	check(IsInGameThread());
	ENQUEUE_RENDER_COMMAND(UniSetGalaxyShapeTune)([Tune](FRHICommandListImmediate&) { FUniRenderer::Get().GalShapeTuneRT = Tune; });
}

void FUniRenderer::QueueGalaxyMap_RenderThread(const FUniFrameData& F)
{
	check(IsInRenderingThread());
	const uint32 Slots = FMath::Min(F.GalMapSlots, uint32(FUniRenderStats::MaxGalMapSlots));
	if (Slots != GalMapSlotsRT || F.GalMapSize != GalMapSizeRT || F.GalMapConfig != GalMapConfigRT)
	{
		// D-214: a new array (slots, size, or the cache emptied): every slot is baked again.
		GalMapTexture.SafeRelease();
		GalMapSlotsRT = Slots;
		GalMapSizeRT = F.GalMapSize;
		GalMapConfigRT = F.GalMapConfig;
		GalMapSlotRT.Reset();
		GalMapSlotRT.SetNum(int32(Slots));
		for (int32 I = 0; I < FUniRenderStats::MaxGalMapSlots; ++I) { Stats.GalMapBaked[I] = 0u; }
	}
	for (const FUniFrameData::FGalMapBake& Bk : F.GalMapBakes)
	{
		if (int32(Bk.Slot) >= GalMapSlotRT.Num()) { continue; }
		FGalMapSlotRT& Sl = GalMapSlotRT[Bk.Slot];
		if (Sl.Epoch == Bk.Epoch) { continue; }   // under way, or done
		// A new map in this slot (or the same galaxy with its dust): from the first row.
		Sl.Epoch = Bk.Epoch;
		Sl.RowsDone = 0u;
		Sl.bComplete = false;
		Sl.bDust = Bk.bDust != 0u;
		Sl.Params = { Bk.Params[0], Bk.Params[1] };
	}
	GalMapBudgetRT = F.GalMapBudget;
}

void FUniRenderer::BakeGalaxyMaps_RenderThread(FRHICommandListImmediate& RHICmdList)
{
	check(IsInRenderingThread());
	if (GalMapSlotsRT == 0u || GalMapSizeRT == 0u || !UniShadersEnabled()) { return; }
	bool bWork = false;
	for (const FGalMapSlotRT& Sl : GalMapSlotRT) { bWork = bWork || (Sl.Epoch != 0u && !Sl.bComplete && Sl.Params.Num() == 2); }
	if (!bWork) { return; }
	TRACE_CPUPROFILER_EVENT_SCOPE(Uni_GalaxyMapBake_RT);
	FRDGBuilder GraphBuilder(RHICmdList);
	{
		RDG_EVENT_SCOPE(GraphBuilder, "Uni.GalaxyMap.Bake");   // D-215
		const uint32 Size = GalMapSizeRT;
		const uint32 NumMips = uint32(FMath::FloorLog2(Size)) + 1u;
		FRDGTextureRef Tex;
		if (!GalMapTexture.IsValid())
		{
			Tex = GraphBuilder.CreateTexture(FRDGTextureDesc::Create2DArray(FIntPoint(int32(Size), int32(Size)), PF_FloatRGBA, FClearValueBinding::Black,
				TexCreate_ShaderResource | TexCreate_UAV, uint16(GalMapSlotsRT), uint8(NumMips)), TEXT("UniGalMap"));
			GalMapTexture = GraphBuilder.ConvertToExternalTexture(Tex);
		}
		else { Tex = GraphBuilder.RegisterExternalTexture(GalMapTexture, TEXT("UniGalMap")); }
		// The frame's texel budget, slot by slot: rows of mip 0, then the mips once a slot's last row is in.
		uint32 Texels = FMath::Max(GalMapBudgetRT, Size);
		for (int32 S = 0; S < GalMapSlotRT.Num() && Texels >= Size; ++S)
		{
			FGalMapSlotRT& Sl = GalMapSlotRT[S];
			if (Sl.Epoch == 0u || Sl.bComplete || Sl.Params.Num() != 2) { continue; }
			const uint32 Rows = FMath::Clamp(Texels / Size, 1u, Size - Sl.RowsDone);
			Texels -= Rows * Size;
			{
				FUniGalMapBakeCS::FParameters* P = GraphBuilder.AllocParameters<FUniGalMapBakeCS::FParameters>();
				P->InMapParams = GraphBuilder.CreateSRV(UploadStructured(GraphBuilder, TEXT("UniGalMapParams"), Sl.Params));
				P->MapSize = Size;
				P->MapRow0 = Sl.RowsDone;
				P->MapRows = Rows;
				P->bMapDust = Sl.bDust ? 1u : 0u;
				P->MapSlot = uint32(S);
				P->OutMap = GraphBuilder.CreateUAV(FRDGTextureUAVDesc(Tex, 0));
				TShaderMapRef<FUniGalMapBakeCS> CS(GetGlobalShaderMap(GMaxRHIFeatureLevel));
				FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("Uni.GalaxyMap.Bake slot %d rows %u-%u of %u", S, Sl.RowsDone, Sl.RowsDone + Rows, Size), CS, P,
					FIntVector(FMath::DivideAndRoundUp(int32(Size), 8), FMath::DivideAndRoundUp(int32(Rows), 8), 1));
			}
			Sl.RowsDone += Rows;
			if (Sl.RowsDone >= Size)
			{
				for (uint32 M = 1u; M < NumMips; ++M)
				{
					FUniGalMapDownCS::FParameters* P = GraphBuilder.AllocParameters<FUniGalMapDownCS::FParameters>();
					const uint32 Sm = FMath::Max(Size >> M, 1u);
					P->MapSize = Sm;
					P->MapSlot = uint32(S);
					P->InMapMip = GraphBuilder.CreateSRV(FRDGTextureSRVDesc::CreateForMipLevel(Tex, int32(M - 1u)));
					P->OutMap = GraphBuilder.CreateUAV(FRDGTextureUAVDesc(Tex, uint8(M)));
					TShaderMapRef<FUniGalMapDownCS> CS(GetGlobalShaderMap(GMaxRHIFeatureLevel));
					FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("Uni.GalaxyMap.Mip slot %d %u (%u^2)", S, M, Sm), CS, P, FIntVector(FMath::DivideAndRoundUp(int32(Sm), 8), FMath::DivideAndRoundUp(int32(Sm), 8), 1));
				}
				Sl.bComplete = true;
				Stats.GalMapBaked[S] = Sl.Epoch;
			}
		}
		Stats.GalMapBakeFrames.fetch_add(1u);
	}   // D-215: the scope closes before Execute (RDG: no open scope at Execute)
	GraphBuilder.Execute();
}

FRDGTextureRef FUniRenderer::RegisterGalaxyMap_RenderThread(FRDGBuilder& GraphBuilder)
{
	check(IsInRenderingThread());
	if (GalMapTexture.IsValid()) { return GraphBuilder.RegisterExternalTexture(GalMapTexture, TEXT("UniGalMap")); }
	if (!GalMapDummy.IsValid())
	{
		FRDGTextureRef D = GraphBuilder.CreateTexture(FRDGTextureDesc::Create2DArray(FIntPoint(1, 1), PF_FloatRGBA, FClearValueBinding::Black, TexCreate_ShaderResource | TexCreate_UAV, 1, 1), TEXT("UniGalMapDummy"));
		AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(D), FLinearColor(0.0f, 0.0f, 0.0f, 0.0f));
		GalMapDummy = GraphBuilder.ConvertToExternalTexture(D);
		return D;
	}
	return GraphBuilder.RegisterExternalTexture(GalMapDummy, TEXT("UniGalMapDummy"));
}

FRDGTextureRef FUniRenderer::RegisterGalaxyTexture_RenderThread(FRDGBuilder& GraphBuilder, int32 Slot)
{
	check(IsInRenderingThread());
	if (Slot < 0 || Slot >= GalaxyTextureSlots) { return RegisterNanDummy_RenderThread(GraphBuilder); }
	static const TCHAR* Names[GalaxyTextureSlots] = { TEXT("UniGalWarpFine"), TEXT("UniGalWarpLarge"), TEXT("UniGalDetail"), TEXT("UniNebDetail"), TEXT("UniGalShape") };
	if (bGalDirty[Slot])
	{
		bGalDirty[Slot] = false;
		GalTexture[Slot].SafeRelease();
		const uint32 Size = GalSizeRT[Slot];
		TArray<TArray<FUintVector2>>& Mips = GalMipsRT[Slot];
		if (Size > 0u && Mips.Num() > 0)
		{
			const FRDGTextureDesc Desc = FRDGTextureDesc::Create3D(FIntVector(int32(Size)), PF_FloatRGBA, FClearValueBinding::Black,
				TexCreate_ShaderResource | TexCreate_UAV, uint8(Mips.Num()));
			FRDGTextureRef Tex = GraphBuilder.CreateTexture(Desc, Names[Slot]);
			for (int32 M = 0; M < Mips.Num(); ++M)
			{
				const uint32 S = FMath::Max(Size >> M, 1u);
				if (uint64(Mips[M].Num()) != uint64(S) * S * S) { UE_LOG(LogTemp, Error, TEXT("UnifiedUniverse: galaxy texture %d mip %d has %d texels, expected %u^3"), Slot, M, Mips[M].Num(), S); continue; }
				UniUploadFieldMip(GraphBuilder, Tex, M, S, Mips[M]);   // UploadStructured copies the texels into the graph
			}
			Mips.Empty();
			GalTexture[Slot] = GraphBuilder.ConvertToExternalTexture(Tex);
			return Tex;
		}
		Mips.Empty();
	}
	if (GalTexture[Slot].IsValid()) { return GraphBuilder.RegisterExternalTexture(GalTexture[Slot], Names[Slot]); }
	return RegisterNanDummy_RenderThread(GraphBuilder);
}

FRDGBufferRef FUniRenderer::RegisterPool_RenderThread(FRDGBuilder& GraphBuilder)
{
	check(IsInRenderingThread());
	if (!Pool.IsValid())
	{
		FRDGBufferDesc Desc = FRDGBufferDesc::CreateStructuredDesc(UniGpuLayout::ObjectBytes, UniGpuLayout::PoolCapacity);
		Desc.Usage |= EBufferUsageFlags::SourceCopy;   // readback of emitter objects (see AddEnqueueCopyPass notes, ULS)
		FRDGBufferRef Created = GraphBuilder.CreateBuffer(Desc, TEXT("UniObjectPool"));
		// Zeroed for tidiness only. A zero record is NOT hidden; correctness comes from the cell
		// table, which lists a range only once its place pass has written or blanked every slot.
		AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Created), 0u);
		Pool = GraphBuilder.ConvertToExternalBuffer(Created);
		return Created;
	}
	return GraphBuilder.RegisterExternalBuffer(Pool, TEXT("UniObjectPool"));
}

FRDGBufferRef FUniRenderer::RegisterSlices_RenderThread(FRDGBuilder& GraphBuilder)
{
	if (bTablesDirty || !SlicesBuffer.IsValid())
	{
		FRDGBufferRef S = UploadStructured(GraphBuilder, TEXT("UniSlices"), SlicesRT);
		FRDGBufferRef L = UploadStructured(GraphBuilder, TEXT("UniLut"), LutRT);
		SlicesBuffer = GraphBuilder.ConvertToExternalBuffer(S);
		LutBuffer = GraphBuilder.ConvertToExternalBuffer(L);
		bTablesDirty = false;
		return S;
	}
	return GraphBuilder.RegisterExternalBuffer(SlicesBuffer, TEXT("UniSlices"));
}

FRDGBufferRef FUniRenderer::RegisterLut_RenderThread(FRDGBuilder& GraphBuilder)
{
	if (!LutBuffer.IsValid()) { RegisterSlices_RenderThread(GraphBuilder); }
	return GraphBuilder.RegisterExternalBuffer(LutBuffer, TEXT("UniLut"));
}

void FUniRenderer::Release_RenderThread()
{
	check(IsInRenderingThread());
	Pool.SafeRelease();
	SlicesBuffer.SafeRelease();
	LutBuffer.SafeRelease();
	WebTexture.SafeRelease();
	WebDummy.SafeRelease();
	WebMipsRT.Empty();
	for (int32 S = 0; S < GalaxyTextureSlots; ++S) { GalTexture[S].SafeRelease(); GalMipsRT[S].Empty(); }   // D-179
	GalMapTexture.SafeRelease(); GalMapDummy.SafeRelease(); GalMapSlotRT.Reset(); GalMapSlotsRT = 0u; GalMapSizeRT = 0u;   // D-212 / D-214
	PromoteRing.Empty();
	ActivateRing.Empty();
	{
		FScopeLock Lock(&ActivationLock);
		ActivationsReady.Reset();
	}
	PickRing.Empty();    // D-193
	QueryRing.Empty();
	{
		FScopeLock Lock(&ApiLock);
		PicksReady.Reset();
		QueriesReady.Reset();
	}
	for (TRefCountPtr<IPooledRenderTarget>& M : BackgroundMaps) { M.SafeRelease(); }
	FarMapTexture.SafeRelease(); FarMapSlices.SafeRelease(); FarMapSize = 0;   // D-228
	NebGridTableBuf.SafeRelease(); NebGridFreeBuf.SafeRelease(); NebGridCounterBuf.SafeRelease(); NebGridPool.SafeRelease();   // D-252
	NebGridPlanner = UniCore::FNebGridPlanner();
	NebGridReadback.Reset();
	NebGridLastFrame = ~0ull;
	FarCtl = UniCore::FFarCacheControl();
	bFarHaveKey = false;
	TemporalVolume.SafeRelease(); TemporalSlices.SafeRelease(); TemporalDepth.SafeRelease(); TemporalAge.SafeRelease(); TemporalMoments.SafeRelease();   // D-184, D-240, D-251
	bTemporalHave = false;
	PreSlices = nullptr; PreBuilder = nullptr; PreView = nullptr; PreFrameRT = ~0ull;   // D-246
	bBgHaveCur = bBgFilling = false;
	BgFillMask = 0u;
	BgFilledVersion = ~0u;
	BgBlendFrames = 0;
	RenderFrame = FUniFrameData();
	bTablesDirty = true;
}

void FUniRenderer::RenderVolume_RenderThread(FRDGBuilder& GraphBuilder, const FSceneView& View, const FScreenPassRenderTarget& Output,
	FRDGTextureRef SceneDepth, const FIntRect& DepthViewRect, float PreExposure, FRDGTextureRef& OutSlices, FIntPoint& OutMarchSize,
	bool bBeforeTSR, FVector2f JitterPx)
{
	const FUniFrameData& F = RenderFrame;
	TRACE_CPUPROFILER_EVENT_SCOPE(Uni_RenderVolume);
	RDG_EVENT_SCOPE(GraphBuilder, "Uni.Volume");
	const FIntRect OutRect = Output.ViewRect;
	// Post-TSR: unjittered (W2). D-246: before TSR too: the pixels (and the history) are the
	// unjittered centres, and only the march's rays take the jitter (RayJitterPx), as CloudAtmosphere's.
	const FMatrix Proj = View.ViewMatrices.ComputeProjectionNoAAMatrix();
	const float TanX = 1.0f / float(Proj.M[0][0]);
	const float TanY = 1.0f / float(Proj.M[1][1]);
	// D-246: CloudAtmosphere's resolve marches at full resolution (one pixel in N x N a frame):
	// its own divisor, and four times the pixel budget (the rays a frame as D-240's half
	// resolution sliced 2 x 2 at most).
	const bool bCloudResolve = CVarUniVolumeResolve.GetValueOnRenderThread() != 0;
	const int32 Div = FMath::Clamp(bCloudResolve ? CVarUniVolumeResolveDivisor.GetValueOnRenderThread() : CVarUniVolumeDivisor.GetValueOnRenderThread(), 1, 8);
	const double PixelBudget = double(FMath::Max(CVarUniVolumeMaxMarchPixels.GetValueOnRenderThread(), 0)) * (bCloudResolve ? 4.0 : 1.0);
	FIntPoint MarchSize(1, 1);
	// D-196: a pixel budget; D-198: it falls with speed (the travel curve) to uu.VolumeTravelPixelScale
	// of itself at 10 Mpc/s: past ~8 march pixels of motion a frame the history is dropped and the
	// glow is the fresh quarter alone (D-194), so detail is not seen there anyway.
	// Quantised to quarters of the curve: the march size (and so its history) changes only there.
	const double SpeedQ = FMath::RoundToDouble(double(FMath::Clamp(F.SpeedAmount, 0.0f, 1.0f)) * 4.0) / 4.0;
	const double TravelScale = FMath::Lerp(1.0, double(FMath::Clamp(CVarUniVolumeTravelPixelScale.GetValueOnRenderThread(), 0.05f, 1.0f)), SpeedQ);
	// D-200: the auto budget (the GPU frame time) can take it lower still; the smaller wins.
	const double BudgetScale = FMath::Min(TravelScale, double(FMath::Clamp(F.VolumeBudgetScale, 0.05f, 1.0f)));
	UniCore::VolumeMarchSize(OutRect.Width(), OutRect.Height(), Div, PixelBudget * BudgetScale, MarchSize.X, MarchSize.Y);
	OutMarchSize = MarchSize;

	// Shared inputs. The view's ThetaPixel is the march texel's, so prefiltering and
	// supersampling follow the resolution actually marched.
	UniCore::FVolumeViewGPU VV = F.VolumeView;
	VV.ThetaPixel = 2.0f * TanX / float(MarchSize.X);
	FRDGBufferRef ParamBuf = UploadStructured(GraphBuilder, TEXT("UniVolumeParams"), F.VolumeParams);
	FRDGBufferRef LutBuf = UploadStructured(GraphBuilder, TEXT("UniVolumeLut"), F.VolumeLut);
	FRDGTextureRef WebTex = RegisterWebTexture_RenderThread(GraphBuilder);   // D-164
	FRDGTextureRef GalTex[GalaxyTextureSlots];
	for (int32 S = 0; S < GalaxyTextureSlots; ++S) { GalTex[S] = RegisterGalaxyTexture_RenderThread(GraphBuilder, S); }   // D-179
	FRHISamplerState* WebSampler = TStaticSamplerState<SF_Trilinear, AM_Wrap, AM_Wrap, AM_Wrap>::GetRHI();
	FRDGTextureRef MapTex = RegisterGalaxyMap_RenderThread(GraphBuilder);   // D-212
	if (!GalaxyMapComplete_RenderThread(VV.MapSlot, F.GalMapVolumeEpoch)) { VV.MapCarrier = 0u; }   // D-214: only the slot's bake of this frame's epoch
	// D-246: the blue-noise tile, at its full size (CloudAtmosphere reads the whole texture); the
	// engine's black dummy and size 0 x 0 (the hashed draws) without it.
	FRHITexture* NoiseRHI = nullptr;
	if (CVarUniVolumeBlueNoise.GetValueOnRenderThread() != 0 && F.BlueNoiseResource && F.BlueNoiseResource->TextureRHI.IsValid()) { NoiseRHI = F.BlueNoiseResource->TextureRHI.GetReference(); }
	const FIntVector NoiseSize = NoiseRHI ? NoiseRHI->GetSizeXYZ() : FIntVector(0, 0, 0);
	const FUintVector2 BlueNoiseSize = NoiseRHI && NoiseSize.X > 0 && NoiseSize.Y > 0 ? FUintVector2(uint32(NoiseSize.X), uint32(NoiseSize.Y)) : FUintVector2(0u, 0u);
	FRHITexture* BlueNoiseTex = BlueNoiseSize.X > 0u ? NoiseRHI : GBlackTexture->TextureRHI.GetReference();
	// D-252: the nebula grid's bindings: one-element dummies (no levels: never read) until the grid's
	// update below binds its own.
	FRDGBufferRef NebHeaderRDG = nullptr, NebTableRDG = nullptr;
	FRDGTextureRef NebPoolRDG = nullptr;
	uint32 NebGridLevelsNow = 0u;
	{
		TArray<FVector4f> H0; H0.Add(FVector4f(0.0f, 0.0f, 0.0f, 0.0f));
		NebHeaderRDG = UploadStructured(GraphBuilder, TEXT("UniNebGridHeaderDummy"), H0);
		NebTableRDG = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateBufferDesc(sizeof(uint32), 1u), TEXT("UniNebGridTableDummy"));
		AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(NebTableRDG, PF_R32_UINT), UniHlsl::UNI_NEB_GRID_UNBAKED);
		NebPoolRDG = GraphBuilder.CreateTexture(FRDGTextureDesc::Create3D(FIntVector(1, 1, 1), PF_FloatRGBA, FClearValueBinding::Black, TexCreate_ShaderResource | TexCreate_UAV, 1), TEXT("UniNebGridPoolDummy"));
		AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(NebPoolRDG), FLinearColor(0.0f, 0.0f, 1.0f, 1.0f));
	}
	auto FillCommonWith = [&](FUniVolumeCommonParameters& C, const TArray<UniCore::FCarrierGPU>& Carriers, const UniCore::FVolumeViewGPU& V, FRDGBufferRef InParamBuf, FRDGBufferRef InLutBuf)
	{
		C.UniWebTexture = WebTex;
		C.UniWebSampler = WebSampler;
		C.UniGalWarpFine = GalTex[0];   // D-179
		C.UniGalWarpLarge = GalTex[1];
		C.UniGalDetail = GalTex[2];
		C.UniGalShape = GalTex[4];      // D-259
		C.UniGalShapeTune = GalShapeTuneRT;
		C.UniGalMap = MapTex;           // D-212
		C.UniNebDetail = GalSizeRT[3] > 0u ? GalTex[3] : GalTex[2];   // D-249: galaxy_detail unless one is configured
		C.UniBlueNoise = BlueNoiseTex;  // D-246
		C.UniBlueNoiseSize = BlueNoiseSize;
		C.UniNebTune = F.NebTune;       // D-248
		C.UniNebTune2 = F.NebTune2;
		C.UniNebTune3 = F.NebTune3;   // D-251
		C.UniNebGridHeader = GraphBuilder.CreateSRV(NebHeaderRDG);   // D-252
		C.UniNebGridTable = GraphBuilder.CreateSRV(NebTableRDG, PF_R32_UINT);
		C.UniNebGridPool = NebPoolRDG;
		C.UniNebGridSampler = TStaticSamplerState<SF_Bilinear, AM_Clamp, AM_Clamp, AM_Clamp>::GetRHI();
		TArray<UniCore::FVolumeViewGPU> One; One.Add(V);
		One[0].NumCarriers = uint32(Carriers.Num());
		// D-252: the grid as it is this frame (a snapshot's view keeps its spiral's index; off without levels).
		One[0].NebGridCount = V.NebGridCount > 0u ? NebGridLevelsNow : 0u;
		C.InCarriers = GraphBuilder.CreateSRV(UploadStructured(GraphBuilder, TEXT("UniVolumeCarriers"), Carriers));
		C.InParams = GraphBuilder.CreateSRV(InParamBuf);
		C.InLut = GraphBuilder.CreateSRV(InLutBuf);
		C.InVolumeView = GraphBuilder.CreateSRV(UploadStructured(GraphBuilder, TEXT("UniVolumeView"), One));
		C.ViewForward = FVector3f(UniAxis(F, View.GetViewDirection()));
		C.ViewRight = FVector3f(UniAxis(F, View.GetViewRight()));
		C.ViewUp = FVector3f(UniAxis(F, View.GetViewUp()));
		C.TanHalfFovX = TanX;
		C.TanHalfFovY = TanY;
		C.Pad0 = 0.0f;
		C.WarpVelBeta = WarpVelBetaOf(F);   // D-190
		C.WarpDopplerKQ = WarpDopplerKQOf();
		C.ShiftVelAmount = ShiftVelAmountOf(F);   // D-230
		C.ShiftKBoost = FVector4f(F.ShiftK, F.ShiftBoostFrom, F.ShiftBoost, 0.0f);   // D-268
	};
	auto FillCommon = [&](FUniVolumeCommonParameters& C, const TArray<UniCore::FCarrierGPU>& Carriers, const UniCore::FVolumeViewGPU& V)
	{
		FillCommonWith(C, Carriers, V, ParamBuf, LutBuf);
	};
	// D-252: the nebula grid. Planned once a game frame (UniCore::FNebGridPlanner: the levels' boxes
	// about the camera, the bricks released and processed), its update passes (pass 7: reset,
	// release, classify + allocate, bake), then the marches read it (VV, every view's Common).
	{
		RDG_EVENT_SCOPE(GraphBuilder, "Uni.NebulaGrid");
		const FUniFrameData::FNebGridFrame& Ng = F.NebGrid;
		if (!Ng.bOn || !UniShadersEnabled())
		{
			if (NebGridPlanner.IsConfigured() || NebGridPool.IsValid())
			{
				NebGridPlanner = UniCore::FNebGridPlanner();
				NebGridTableBuf.SafeRelease(); NebGridFreeBuf.SafeRelease(); NebGridCounterBuf.SafeRelease(); NebGridPool.SafeRelease();
				NebGridReadback.Reset();
				NebGridLastFrame = ~0ull;
			}
			Stats.NebGridLevels = 0u;
			Stats.NebGridPoolKiB = 0u;
			Stats.NebGridPending = 0u;
		}
		else
		{
			const bool bLayout = NebGridPlanner.Configure(Ng.Config, Ng.Key);
			const UniCore::FNebGridLayout& L = NebGridPlanner.Layout();
			FRDGBufferRef TableB, FreeB, CountB;
			FRDGTextureRef PoolT;
			if (bLayout || !NebGridTableBuf.IsValid() || !NebGridFreeBuf.IsValid() || !NebGridCounterBuf.IsValid() || !NebGridPool.IsValid())
			{
				TableB = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateBufferDesc(sizeof(uint32), FMath::Max(L.TableSize, 1u)), TEXT("UniNebGridTable"));
				FreeB = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateBufferDesc(sizeof(uint32), FMath::Max(L.Slots, 1u)), TEXT("UniNebGridFree"));
				CountB = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateBufferDesc(sizeof(uint32), 2u * UniHlsl::UNI_NEB_GRID_MAX_LEVELS), TEXT("UniNebGridCounters"));
				PoolT = GraphBuilder.CreateTexture(FRDGTextureDesc::Create3D(FIntVector(int32(L.TexX()), int32(L.TexY()), int32(L.TexZ())), PF_FloatRGBA, FClearValueBinding::Black, TexCreate_ShaderResource | TexCreate_UAV, 1), TEXT("UniNebGridPool"));
				AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(TableB, PF_R32_UINT), UniHlsl::UNI_NEB_GRID_UNBAKED);
				AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(FreeB, PF_R32_UINT), 0u);
				AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(CountB, PF_R32_UINT), 0u);
				AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(PoolT), FLinearColor(0.0f, 0.0f, 1.0f, 1.0f));
				NebGridTableBuf = GraphBuilder.ConvertToExternalBuffer(TableB);
				NebGridFreeBuf = GraphBuilder.ConvertToExternalBuffer(FreeB);
				NebGridCounterBuf = GraphBuilder.ConvertToExternalBuffer(CountB);
				NebGridPool = GraphBuilder.ConvertToExternalTexture(PoolT);
				NebGridReadback.Reset();
			}
			else
			{
				TableB = GraphBuilder.RegisterExternalBuffer(NebGridTableBuf);
				FreeB = GraphBuilder.RegisterExternalBuffer(NebGridFreeBuf);
				CountB = GraphBuilder.RegisterExternalBuffer(NebGridCounterBuf);
				PoolT = GraphBuilder.RegisterExternalTexture(NebGridPool, TEXT("UniNebGridPool"));
			}
			// The plan, once a game frame (a second view this frame reads the same boxes).
			const bool bPlan = F.FrameNumber != NebGridLastFrame;
			if (bPlan)
			{
				NebGridPlanner.Update(Ng.CamField, Ng.MidZ, FMath::Max(Ng.Budget, 1u), NebGridOps);
				NebGridLastFrame = F.FrameNumber;
			}
			else { NebGridOps.ResetMask = 0u; NebGridOps.Release.clear(); NebGridOps.Process.clear(); }
			TArray<FVector4f> Hdr;
			Hdr.Reserve(int32(NebGridOps.Headers.size()));
			for (const UniHlsl::float4& Hv : NebGridOps.Headers) { Hdr.Add(FVector4f(Hv.x, Hv.y, Hv.z, Hv.w)); }
			NebHeaderRDG = UploadStructured(GraphBuilder, TEXT("UniNebGridHeader"), Hdr);
			// The update passes: the table and pool written there, so their read bindings in this
			// struct stay the dummies.
			const TArray<UniCore::FCarrierGPU> NoCarriers;
			auto UpdateParams = [&](FRDGBufferRef InOps, FRDGBufferRef InOpSlot, uint32 InCount) -> FUniNebGridUpdateParameters*
			{
				FUniNebGridUpdateParameters* P = GraphBuilder.AllocParameters<FUniNebGridUpdateParameters>();
				FillCommonWith(P->Common, NoCarriers, VV, ParamBuf, LutBuf);
				P->UniNebGridOps = GraphBuilder.CreateSRV(InOps);
				P->UniNebGridOpSlot = GraphBuilder.CreateUAV(InOpSlot);
				P->UniNebGridTableRW = GraphBuilder.CreateUAV(TableB, PF_R32_UINT);
				P->UniNebGridFree = GraphBuilder.CreateUAV(FreeB, PF_R32_UINT);
				P->UniNebGridCounters = GraphBuilder.CreateUAV(CountB, PF_R32_UINT);
				P->UniNebGridPoolRW = GraphBuilder.CreateUAV(PoolT);
				P->NebGridOpCount = InCount;
				P->NebGridLevel = 0u;
				P->NebGridResetCount = 0u;
				P->NebGridParam = Ng.ParamIndex;
				return P;
			};
			TArray<UniCore::FNebGridOpGPU> NoOps;
			FRDGBufferRef DummyOps = UploadStructured(GraphBuilder, TEXT("UniNebGridOpsDummy"), NoOps);
			FRDGBufferRef DummySlot = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), 1u), TEXT("UniNebGridOpSlotDummy"));
			FGlobalShaderMap* Sm = GetGlobalShaderMap(View.GetFeatureLevel());
			for (int32 K = 0; K < int32(L.Levels.size()); ++K)
			{
				if (!(NebGridOps.ResetMask & (1u << uint32(K)))) { continue; }
				const uint32 N = FMath::Max(L.Levels[K].SlotCount, L.Levels[K].Entries);
				FUniNebGridUpdateParameters* P = UpdateParams(DummyOps, DummySlot, 0u);
				P->NebGridLevel = uint32(K);
				P->NebGridResetCount = N;
				TShaderMapRef<FUniNebGridResetCS> CS(Sm);
				FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("Uni.NebulaGrid.Reset level %d", K), CS, P, FIntVector(FMath::DivideAndRoundUp(int32(N), 64), 1, 1));
			}
			if (NebGridOps.Release.size() > 0)
			{
				TArray<UniCore::FNebGridOpGPU> Rel(NebGridOps.Release.data(), int32(NebGridOps.Release.size()));
				FUniNebGridUpdateParameters* P = UpdateParams(UploadStructured(GraphBuilder, TEXT("UniNebGridRelease"), Rel), DummySlot, uint32(Rel.Num()));
				TShaderMapRef<FUniNebGridReleaseCS> CS(Sm);
				FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("Uni.NebulaGrid.Release %d", Rel.Num()), CS, P, FIntVector(FMath::DivideAndRoundUp(Rel.Num(), 64), 1, 1));
			}
			const int32 NumProc = int32(NebGridOps.Process.size());
			if (NumProc > 0)
			{
				TArray<UniCore::FNebGridOpGPU> Proc(NebGridOps.Process.data(), NumProc);
				FRDGBufferRef OpsB = UploadStructured(GraphBuilder, TEXT("UniNebGridProcess"), Proc);
				FRDGBufferRef SlotB = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), uint32(NumProc)), TEXT("UniNebGridOpSlot"));
				const FIntVector Groups(FMath::Min(NumProc, 65535), FMath::DivideAndRoundUp(NumProc, 65535), 1);
				{
					FUniNebGridUpdateParameters* P = UpdateParams(OpsB, SlotB, uint32(NumProc));
					TShaderMapRef<FUniNebGridAllocCS> CS(Sm);
					FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("Uni.NebulaGrid.Classify %d", NumProc), CS, P, Groups);
				}
				{
					FUniNebGridUpdateParameters* P = UpdateParams(OpsB, SlotB, uint32(NumProc));
					TShaderMapRef<FUniNebGridBakeCS> CS(Sm);
					FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("Uni.NebulaGrid.Bake %d", NumProc), CS, P, Groups);
				}
			}
			// The counters read back a few frames late (uu.Perf: free slots, overflows).
			if (!NebGridReadback.IsValid()) { NebGridReadback = MakeShared<FNebGridReadbackRT>(); NebGridReadback->Counters = MakeUnique<FRHIGPUBufferReadback>(TEXT("UniNebGridCountersReadback")); }
			if (NebGridReadback->bPending && NebGridReadback->Counters->IsReady())
			{
				const uint32* C = static_cast<const uint32*>(NebGridReadback->Counters->Lock(2u * UniHlsl::UNI_NEB_GRID_MAX_LEVELS * sizeof(uint32)));
				for (int32 K = 0; K < FUniRenderStats::MaxNebGridLevels; ++K)
				{
					Stats.NebGridFree[K] = C[K];
					Stats.NebGridOverflow[K] = C[UniHlsl::UNI_NEB_GRID_MAX_LEVELS + uint32(K)];
				}
				NebGridReadback->Counters->Unlock();
				NebGridReadback->bPending = false;
			}
			if (!NebGridReadback->bPending)
			{
				AddEnqueueCopyPass(GraphBuilder, NebGridReadback->Counters.Get(), CountB, 2u * UniHlsl::UNI_NEB_GRID_MAX_LEVELS * sizeof(uint32));
				NebGridReadback->bPending = true;
			}
			NebTableRDG = TableB;
			NebPoolRDG = PoolT;
			NebGridLevelsNow = uint32(L.Levels.size());
			Stats.NebGridLevels = NebGridLevelsNow;
			Stats.NebGridPoolKiB = uint32(FMath::Min<uint64>((L.PoolBytes() + L.TableBytes()) / 1024ull, 0xFFFFFFFFull));
			Stats.NebGridPending = uint32(NebGridPlanner.Pending());
			if (bPlan)
			{
				Stats.NebGridProcessed = uint32(NumProc);
				Stats.NebGridProcessedTotal += uint64(NumProc);
				Stats.NebGridLevelResets = NebGridPlanner.LevelResets;
			}
			for (int32 K = 0; K < FUniRenderStats::MaxNebGridLevels; ++K) { Stats.NebGridSlots[K] = K < int32(L.Levels.size()) ? L.Levels[K].SlotCount : 0u; }
		}
		VV.NebGridCount = NebGridLevelsNow;
		VV.NebGridParam = Ng.ParamIndex;
		VV.NebGridFetchMax = Ng.FetchMax;
	}
	FRHISamplerState* PointClamp = TStaticSamplerState<SF_Point, AM_Clamp, AM_Clamp, AM_Clamp>::GetRHI();
	const FIntPoint DepthExtent = SceneDepth->Desc.Extent;
	// March pixel p (0..MarchSize) -> depth UV; output pixel (absolute) -> depth UV.
	const FVector4f MarchToDepthUV(
		float(DepthViewRect.Width()) / float(MarchSize.X) / float(DepthExtent.X), float(DepthViewRect.Height()) / float(MarchSize.Y) / float(DepthExtent.Y),
		float(DepthViewRect.Min.X) / float(DepthExtent.X), float(DepthViewRect.Min.Y) / float(DepthExtent.Y));
	const FVector2f OScale(float(DepthViewRect.Width()) / float(FMath::Max(OutRect.Width(), 1)) / float(DepthExtent.X),
		float(DepthViewRect.Height()) / float(FMath::Max(OutRect.Height(), 1)) / float(DepthExtent.Y));
	const FVector4f OutToDepthUV(OScale.X, OScale.Y,
		float(DepthViewRect.Min.X) / float(DepthExtent.X) - float(OutRect.Min.X) * OScale.X,
		float(DepthViewRect.Min.Y) / float(DepthExtent.Y) - float(OutRect.Min.Y) * OScale.Y);

	// 1. Background direction map (D-136), triple buffered (D-159): a refresh marches all six
	// faces of the back map from one snapshot, a few faces per frame, then rotates it in; the
	// composite cross-fades from the previous map to the current one.
	// D-166: per-pixel background. While the background changes (travel), a map refresh lags it
	// and costs about what marching it per pixel does now that the web is a texture (D-164), so
	// it is marched with the local carriers instead; at rest the map is cheaper and is used.
	const int32 BgMode = FMath::Clamp(CVarUniBackgroundMode.GetValueOnRenderThread(), 0, 2);
	if (F.BackgroundVersion != BgLastVersion)
	{
		BgDirtyInterval = BgLastVersion == ~0u ? (1 << 30) : BgStillFrames + 1;
		BgLastVersion = F.BackgroundVersion;
		BgStillFrames = 0;
	}
	else { ++BgStillFrames; }
	// D-169: the web debug view marches the background carriers (the web) per pixel.
	const int32 WebDebug = FMath::Clamp(CVarUniWebDebug.GetValueOnRenderThread(), 0, 6);
	const uint32 VolDebugMode = WebDebug > 0 ? 5u : uint32(FMath::Clamp(CVarUniVolumeDebug.GetValueOnRenderThread(), 0, 4));
	{
		// D-196: mode 2 marches the background per pixel only while it changes so often that a
		// map refresh per change (six faces) would cost more than marching it with every pixel
		// (about a quarter of the march's pixels a frame, sliced): fast travel. A change now and
		// then (drifting inside a galaxy, a LUT tweak) refreshes the map, cross-faded, instead:
		// before, any change put the background into every pixel's march for StillFrames frames,
		// about doubling the march's steps inside a galaxy. It leaves per-pixel marching once
		// the background has been still for StillFrames frames, as before (hysteresis).
		const int32 Cs = FMath::Clamp(CVarUniBackgroundSize.GetValueOnRenderThread(), 16, 1024);
		const double MapRays = 6.0 * double(Cs) * double(Cs);
		// D-224: the march's pixels before the auto budget (D-200) took them down. Measured on the
		// shrunk march, a slow GPU made per-pixel background look cheaper, which made the GPU slower.
		int32 RefX = 1, RefY = 1;
		UniCore::VolumeMarchSize(OutRect.Width(), OutRect.Height(), Div, PixelBudget * TravelScale, RefX, RefY);
		const double PixelRays = FMath::Max(double(RefX) * double(RefY) * 0.25, 1.0);
		// D-224: inside a galaxy the background stays on its map (UniCore::CameraInsideLocalCarrier).
		const bool bInsideLocal = CVarUniBackgroundPerPixelInside.GetValueOnRenderThread() == 0
			&& UniCore::CameraInsideLocalCarrier(F.VolumeCarriers.GetData(), size_t(F.VolumeCarriers.Num()));
		const int32 Want = CVarUniBackgroundPerPixelInterval.GetValueOnRenderThread();
		const int32 Interval = Want > 0 ? Want : FMath::Clamp(int32(FMath::CeilToDouble(MapRays / PixelRays)), 2, 120);
		const int32 Still = FMath::Max(CVarUniBackgroundStillFrames.GetValueOnRenderThread(), 1);
		if (BgMode != 2 || bInsideLocal) { bBgPerPixel = false; }
		else if (!bBgPerPixel) { bBgPerPixel = BgStillFrames == 0 && BgDirtyInterval <= Interval; }
		else if (BgStillFrames >= Still) { bBgPerPixel = false; }
	}
	const bool bPerPixelBackground = F.BackgroundCarriers.Num() > 0 && (WebDebug > 0 || BgMode == 1 || (BgMode == 2 && bBgPerPixel));
	if (bPerPixelBackground) { Stats.BackgroundPerPixelFrames++; }
	if (bPerPixelBackground)
	{
		// The map is stale once we move; when the map comes back it is marched whole first (no
		// cross-fade from stale light).
		bBgHaveCur = false;
		bBgFilling = false;
		BgFilledVersion = ~0u;
	}
	const bool bBackgroundIn = F.BackgroundCarriers.Num() > 0 && !bPerPixelBackground;
	const int32 CubeSize = FMath::Clamp(CVarUniBackgroundSize.GetValueOnRenderThread(), 16, 1024);
	const int32 FacesPerFrame = FMath::Clamp(CVarUniBackgroundFaces.GetValueOnRenderThread(), 1, 6);
	bool bBackground = false;
	float BackgroundBlend = 1.0f;
	FRDGTextureRef Cube = nullptr;
	FRDGTextureRef CubePrev = nullptr;
	if (bBackgroundIn)
	{
		bool bRecreate = false;
		for (const TRefCountPtr<IPooledRenderTarget>& M : BackgroundMaps) { bRecreate = bRecreate || !M.IsValid() || M->GetDesc().Extent.X != CubeSize; }
		FRDGTextureRef Maps[3];
		if (bRecreate)
		{
			// Float32: radiance per steradian in exposure units overflows half floats (a galaxy disc
			// is ~7e4 per sr at the default exposure; sensitivity and exposure scale it further).
			const FRDGTextureDesc Desc = FRDGTextureDesc::Create2DArray(FIntPoint(CubeSize, CubeSize), PF_A32B32G32R32F, FClearValueBinding::Black, TexCreate_ShaderResource | TexCreate_UAV, 6);
			for (int32 I = 0; I < 3; ++I)
			{
				Maps[I] = GraphBuilder.CreateTexture(Desc, TEXT("UniBackgroundMap"));
				AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Maps[I]), FLinearColor(0.0f, 0.0f, 0.0f, 0.0f));
				BackgroundMaps[I] = GraphBuilder.ConvertToExternalTexture(Maps[I]);
			}
			bBgHaveCur = bBgFilling = false;
			BgFilledVersion = ~0u;
		}
		else
		{
			for (int32 I = 0; I < 3; ++I) { Maps[I] = GraphBuilder.RegisterExternalTexture(BackgroundMaps[I], TEXT("UniBackgroundMap")); }
		}
		// Start a refresh only when none is running: the one in progress finishes from its own
		// snapshot, so all six faces of a map always agree.
		if (!bBgFilling && F.BackgroundVersion != BgFilledVersion)
		{
			BgSnapCarriers = F.BackgroundCarriers;
			BgSnapParams = F.VolumeParams;
			BgSnapLut = F.VolumeLut;
			BgSnapView = F.VolumeView;
			BgSnapView.WebHintScale = 1.0f;   // D-202: the map is kept, so it is marched at full quality (the speed's looser hints are per-pixel only)
			// D-203: no cell glow in the map: it is kept across frames while cells load and fade in,
			// so their glow would stay baked in after their sprites arrive (per pixel it is fresh).
			BgSnapView.GlowLevels = 0u;
			for (int32 K = 0; K < 4; ++K) { BgSnapView.GlowMask[K] = 0u; }
			BgSnapView.MapCarrier = 0u;     // D-212: the background map marches the background carriers alone
			BgFillVersion = F.BackgroundVersion;
			BgFillMask = 0x3Fu;
			bBgFilling = true;
		}
		if (bBgFilling)
		{
			FRDGBufferRef SnapParamBuf = UploadStructured(GraphBuilder, TEXT("UniBackgroundParams"), BgSnapParams);
			FRDGBufferRef SnapLutBuf = UploadStructured(GraphBuilder, TEXT("UniBackgroundLut"), BgSnapLut);
			int32 Budget = bBgHaveCur ? FacesPerFrame : 6;   // the first map is marched at once: no black sky while it fills
			for (uint32 Face = 0; Face < 6 && Budget > 0; ++Face)
			{
				if (!(BgFillMask & (1u << Face))) { continue; }
				FUniVolumeBackgroundCS::FParameters* P = GraphBuilder.AllocParameters<FUniVolumeBackgroundCS::FParameters>();
				FillCommonWith(P->Common, BgSnapCarriers, BgSnapView, SnapParamBuf, SnapLutBuf);
				P->CubeSize = uint32(CubeSize);
				P->FaceBase = Face;
				P->OutCube = GraphBuilder.CreateUAV(Maps[BgBack]);
				TShaderMapRef<FUniVolumeBackgroundCS> CS(GetGlobalShaderMap(View.GetFeatureLevel()));
				RDG_EVENT_SCOPE(GraphBuilder, "Uni.Volume.BackgroundMap");   // D-196: ProfileGPU shows scopes
				FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("Uni.Volume.Background face %u", Face), CS, P, FIntVector(FMath::DivideAndRoundUp(CubeSize, 8), FMath::DivideAndRoundUp(CubeSize, 8), 1));
				BgFillMask &= ~(1u << Face);
				--Budget;
				Stats.BackgroundFacesMarched++;
			}
			if (BgFillMask == 0u)
			{
				// Rotate: previous <- current <- back <- the old previous (overwritten next refresh).
				const int32 OldPrev = BgPrev;
				BgPrev = BgCur;
				BgCur = BgBack;
				BgBack = OldPrev;
				if (!bBgHaveCur) { BgPrev = BgCur; bBgHaveCur = true; }   // nothing to fade from
				BgFilledVersion = BgFillVersion;
				bBgFilling = false;
				BgBlendFrames = 0;
			}
		}
		if (bBgHaveCur)
		{
			bBackground = true;
			Cube = Maps[BgCur];
			CubePrev = Maps[BgPrev];
			const int32 FadeFrames = FMath::DivideAndRoundUp(6, FacesPerFrame);   // one refresh's length
			BackgroundBlend = FMath::Clamp(float(BgBlendFrames + 1) / float(FadeFrames), 0.0f, 1.0f);
			++BgBlendFrames;
		}
	}
	if (!bBackground)
	{
		Cube = GraphBuilder.CreateTexture(FRDGTextureDesc::Create2DArray(FIntPoint(1, 1), PF_A32B32G32R32F, FClearValueBinding::Black, TexCreate_ShaderResource | TexCreate_UAV, 6), TEXT("UniBackgroundDummy"));
		AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Cube), FLinearColor(0.0f, 0.0f, 0.0f, 0.0f));
		CubePrev = Cube;
	}

	// D-228: the far cache (UniCore/UniFarCache.h). While the camera is inside a galaxy and nearly
	// still, the march stops at R and the light from R on comes from a six-face map; each face is
	// re-marched (a few rows a frame, from a snapshot, into its spare layer) as the camera drifts.
	UniCore::FFarCacheSettings FarS;
	FarS.bEnabled = CVarUniVolumeFar.GetValueOnRenderThread() != 0;
	FarS.StartCm = double(FMath::Max(CVarUniVolumeFarStartPc.GetValueOnRenderThread(), 1.0f)) * 3.0856775814913673e18;
	{
		// A face spans 90 degrees: as fine as the march at the view's centre (its size before the
		// auto budget, D-200, so the map is not re-created whenever the budget changes level).
		// D-246: D-240's march (uu.VolumeDivisor, its budget), not the resolve's full resolution:
		// the light past the split is smooth, and a finer map would refresh twice as often for
		// the same parallax and cost four times as much a face.
		int32 Fx = 1, Fy = 1;
		UniCore::VolumeMarchSize(OutRect.Width(), OutRect.Height(), FMath::Clamp(CVarUniVolumeDivisor.GetValueOnRenderThread(), 1, 8), double(FMath::Max(CVarUniVolumeMaxMarchPixels.GetValueOnRenderThread(), 0)), Fx, Fy);
		const int32 Want = CVarUniVolumeFarSize.GetValueOnRenderThread();
		FarS.FaceSize = Want > 0 ? FMath::Clamp(Want, 32, 2048) : FMath::Clamp(FMath::DivideAndRoundUp(int32(FMath::CeilToFloat(float(Fx) / FMath::Max(TanX, 0.05f))), 64) * 64, 128, 1024);
	}
	FarS.OnMotion = FMath::Max(double(CVarUniVolumeFarOnMotion.GetValueOnRenderThread()), 0.0);
	FarS.OffMotion = FMath::Max(double(CVarUniVolumeFarOffMotion.GetValueOnRenderThread()), FarS.OnMotion);
	FarS.OnFrames = FMath::Max(CVarUniVolumeFarOnFrames.GetValueOnRenderThread(), 1);
	FarS.DueTexels = FMath::Max(double(CVarUniVolumeFarDueTexels.GetValueOnRenderThread()), 0.01);
	FarS.FillFrames = FMath::Clamp(CVarUniVolumeFarFillFrames.GetValueOnRenderThread(), 1, 64);
	FRDGTextureRef FarTex = nullptr, FarSl = nullptr;
	bool bFarReset = false;
	if (!FarS.bEnabled)
	{
		if (FarMapTexture.IsValid()) { FarMapTexture.SafeRelease(); FarMapSlices.SafeRelease(); FarMapSize = 0; }
	}
	else if (!FarMapTexture.IsValid() || !FarMapSlices.IsValid() || FarMapSize != FarS.FaceSize)
	{
		const FIntPoint Fsz(FarS.FaceSize, FarS.FaceSize);
		FarTex = GraphBuilder.CreateTexture(FRDGTextureDesc::Create2DArray(Fsz, PF_A32B32G32R32F, FClearValueBinding::Black, TexCreate_ShaderResource | TexCreate_UAV, 12), TEXT("UniFarMap"));
		FarSl = GraphBuilder.CreateTexture(FRDGTextureDesc::Create2DArray(Fsz, PF_R16F, FClearValueBinding::White, TexCreate_ShaderResource | TexCreate_UAV, 12 * UniGpuLayout::VolumeSlices), TEXT("UniFarMapSlices"));
		AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(FarTex), FLinearColor(0.0f, 0.0f, 0.0f, 1.0f));
		AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(FarSl), FLinearColor(1.0f, 1.0f, 1.0f, 1.0f));
		FarMapTexture = GraphBuilder.ConvertToExternalTexture(FarTex);
		FarMapSlices = GraphBuilder.ConvertToExternalTexture(FarSl);
		FarMapSize = FarS.FaceSize;
		bFarReset = true;
	}
	else
	{
		FarTex = GraphBuilder.RegisterExternalTexture(FarMapTexture, TEXT("UniFarMap"));
		FarSl = GraphBuilder.RegisterExternalTexture(FarMapSlices, TEXT("UniFarMapSlices"));
	}
	UniCore::FFarCacheDecision FarD;
	if (F.FrameNumber == FarLastFrame)
	{
		// The same game frame rendered again: as last time, without its fill or history conversion.
		FarD.bUse = FarLast.bUse && FarTex != nullptr && !bFarReset && !bPerPixelBackground && VolDebugMode == 0u;
		FarD.LayerBits = FarLast.LayerBits;
		FarD.Reason = FarLast.Reason;
		bFarResetPending = bFarResetPending || bFarReset;
	}
	else
	{
		UniCore::FFarCacheFrame FarFr;
		FarFr.bEligible = FarTex != nullptr && VolDebugMode == 0u && !bPerPixelBackground
			&& UniCore::CameraInsideLocalCarrier(F.VolumeCarriers.GetData(), size_t(F.VolumeCarriers.Num()));
		FarFr.bLoading = VV.GlowLevels != 0u;
		FarFr.bStepValid = F.bCameraStepValid;
		FarFr.Step[0] = double(F.CameraStepCm.X); FarFr.Step[1] = double(F.CameraStepCm.Y); FarFr.Step[2] = double(F.CameraStepCm.Z);
		{
			const FVector Fw = UniAxis(F, View.GetViewDirection()), Rt = UniAxis(F, View.GetViewRight()), Up = UniAxis(F, View.GetViewUp());
			const double Fa[3] = { Fw.X, Fw.Y, Fw.Z }, Ra[3] = { Rt.X, Rt.Y, Rt.Z }, Ua[3] = { Up.X, Up.Y, Up.Z };
			FarFr.FacesInView = UniCore::CubeFacesInView(Fa, Ra, Ua, double(TanX), double(TanY));
		}
		if (FarFr.bEligible)
		{
			// What the map's light depends on besides the camera's position (more than 1%: re-march).
			UniCore::FFarSceneKey Key = UniCore::FFarSceneKey::Build(F.VolumeCarriers.GetData(), size_t(F.VolumeCarriers.Num()),
				reinterpret_cast<const float*>(F.VolumeParams.GetData()), size_t(F.VolumeParams.Num()) * (sizeof(UniCore::FFieldParamsGPU) / sizeof(float)),
				reinterpret_cast<const float*>(F.VolumeLut.GetData()), size_t(F.VolumeLut.Num()) * 4u);
			FarFr.bSceneChanged = bFarHaveKey && UniCore::FFarSceneKey::Changed(FarKey, Key);
			FarKey = MoveTemp(Key);
			bFarHaveKey = true;
		}
		else { bFarHaveKey = false; }
		// Game frames skipped: their steps are lost, so every face is re-marched (still used meanwhile).
		if (FarLastFrame != ~0ull && F.FrameNumber != FarLastFrame + 1) { FarFr.bSceneChanged = true; }
		if (FarFr.bSceneChanged) { Stats.FarSceneChanges++; }
		FarFr.bReset = bFarReset || bFarResetPending;
		bFarResetPending = false;
		FarD = FarCtl.Update(FarS, FarFr);
		FarLastFrame = F.FrameNumber;
		FarLast = FarD;
		if (FarD.bSnapshot)
		{
			FarSnapCarriers = F.VolumeCarriers;
			for (UniCore::FCarrierGPU& C : FarSnapCarriers) { C.TStart = FMath::Max(C.TStart, float(FarS.StartCm)); }   // local carriers only here
			FarSnapParams = F.VolumeParams;
			FarSnapLut = F.VolumeLut;
			FarSnapView = VV;
			// No cell glow in a kept map (as the background's, D-203): the rules keep the cache off
			// while cells load anyway.
			FarSnapView.GlowLevels = 0u;
			for (int32 K = 0; K < 4; ++K) { FarSnapView.GlowMask[K] = 0u; }
			FarSnapStartCm = float(FarS.StartCm);
		}
		if (FarD.FillFace >= 0 && FarTex)
		{
			const uint32 Face = uint32(FarD.FillFace);
			const uint32 BitsBefore = FarD.LayerBits ^ (FarD.bFillDone ? (1u << Face) : 0u);
			const uint32 Spare = Face + (((BitsBefore >> Face) & 1u) ? 0u : 6u);
			FRDGBufferRef SnapParamBuf = UploadStructured(GraphBuilder, TEXT("UniFarParams"), FarSnapParams);
			FRDGBufferRef SnapLutBuf = UploadStructured(GraphBuilder, TEXT("UniFarLut"), FarSnapLut);
			FUniVolumeFarCS::FParameters* P = GraphBuilder.AllocParameters<FUniVolumeFarCS::FParameters>();
			FillCommonWith(P->Common, FarSnapCarriers, FarSnapView, SnapParamBuf, SnapLutBuf);
			const uint32 Rows = uint32(FarD.RowEnd - FarD.RowBegin);
			P->FarCubeSize = uint32(FarS.FaceSize);
			P->FarFace = Face;
			P->FarLayer = Spare;
			P->FarRow0 = uint32(FarD.RowBegin);
			P->FarRows = Rows;
			P->FarSplitCm = FarSnapStartCm;
			P->OutFar = GraphBuilder.CreateUAV(FarTex);
			P->OutFarSlices = GraphBuilder.CreateUAV(FarSl);
			TShaderMapRef<FUniVolumeFarCS> CS(GetGlobalShaderMap(View.GetFeatureLevel()));
			RDG_EVENT_SCOPE(GraphBuilder, "Uni.Volume.FarMap");   // D-196: ProfileGPU shows scopes
			FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("Uni.Volume.Far face %u rows %d..%d", Face, FarD.RowBegin, FarD.RowEnd), CS, P,
				FIntVector(FMath::DivideAndRoundUp(FarS.FaceSize, 8), FMath::DivideAndRoundUp(int32(Rows), 8), 1));
		}
		if (FarD.bDropHistory) { bTemporalHave = false; Stats.FarHistoryDrops++; }
		Stats.FarFacesFilled = uint32(FarCtl.FacesFilled);
		Stats.FarSwitches = uint32(FarCtl.Switches);
		Stats.FarFramesOn = uint32(FarCtl.FramesOn);
	}
	if (!FarTex)
	{
		// uu.VolumeFar 0 while on: no map to convert the history with, so it is dropped.
		if (FarD.HistSign != 0) { bTemporalHave = false; Stats.FarHistoryDrops++; }
		FarD.bUse = false;
		FarD.HistSign = 0;
	}
	Stats.FarReason = uint32(FarD.Reason);
	Stats.FarMotion = float(FarD.Motion);
	Stats.FarFaceSize = uint32(FarS.FaceSize);
	if (!FarTex)
	{
		FarTex = GraphBuilder.CreateTexture(FRDGTextureDesc::Create2DArray(FIntPoint(1, 1), PF_A32B32G32R32F, FClearValueBinding::Black, TexCreate_ShaderResource | TexCreate_UAV, 1), TEXT("UniFarDummy"));
		FarSl = GraphBuilder.CreateTexture(FRDGTextureDesc::Create2DArray(FIntPoint(1, 1), PF_R16F, FClearValueBinding::White, TexCreate_ShaderResource | TexCreate_UAV, 1), TEXT("UniFarSlicesDummy"));
		AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(FarTex), FLinearColor(0.0f, 0.0f, 0.0f, 1.0f));
		AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(FarSl), FLinearColor(1.0f, 1.0f, 1.0f, 1.0f));
	}
	auto FillFar = [&](FUniVolumeFarParameters& P)
	{
		P.bFar = FarD.bUse ? 1u : 0u;
		P.FarSize = uint32(FMath::Max(FarMapSize, 1));
		P.FarLayerBits = FarD.LayerBits;
		P.FarStartCm = float(FarS.StartCm);
		P.FarTexture = FarTex;
		P.FarSlices = FarSl;
		P.FarSampler = TStaticSamplerState<SF_Bilinear, AM_Clamp, AM_Clamp, AM_Clamp>::GetRHI();
	};

	// 2. March the local carriers at reduced resolution (D-166: with the background's, per pixel;
	// D-228: stopped at R while the far cache is on).
	TArray<UniCore::FCarrierGPU> PerPixelCarriers;
	if (bPerPixelBackground) { PerPixelCarriers = F.VolumeCarriers; PerPixelCarriers.Append(F.BackgroundCarriers); }
	TArray<UniCore::FCarrierGPU> NearCarriers;
	if (FarD.bUse && !bPerPixelBackground)
	{
		NearCarriers = F.VolumeCarriers;
		for (UniCore::FCarrierGPU& C : NearCarriers) { C.TEnd = FMath::Min(C.TEnd, float(FarS.StartCm)); }
	}
	const TArray<UniCore::FCarrierGPU>& MarchCarriers = bPerPixelBackground ? PerPixelCarriers : (FarD.bUse ? NearCarriers : F.VolumeCarriers);
	FRDGTextureRef VolumeTex = GraphBuilder.CreateTexture(FRDGTextureDesc::Create2D(MarchSize, PF_A32B32G32R32F, FClearValueBinding::Black, TexCreate_ShaderResource | TexCreate_UAV), TEXT("UniVolume"));   // float32: see the cube
	FRDGTextureRef Slices = GraphBuilder.CreateTexture(FRDGTextureDesc::Create2DArray(MarchSize, PF_R16F, FClearValueBinding::White, TexCreate_ShaderResource | TexCreate_UAV, UniGpuLayout::VolumeSlices), TEXT("UniVolumeSlices"));
	FRDGTextureRef DepthTex = GraphBuilder.CreateTexture(FRDGTextureDesc::Create2D(MarchSize, PF_G32R32F, FClearValueBinding::Black, TexCreate_ShaderResource | TexCreate_UAV), TEXT("UniVolumeDepth"));
	FRDGTextureRef AgeTex = GraphBuilder.CreateTexture(FRDGTextureDesc::Create2D(MarchSize, PF_G16R16F, FClearValueBinding::White, TexCreate_ShaderResource | TexCreate_UAV), TEXT("UniVolumeAge"));   // D-240; D-246: (all, own)
	FRDGTextureRef MomTex = GraphBuilder.CreateTexture(FRDGTextureDesc::Create2D(MarchSize, PF_G32R32F, FClearValueBinding::Black, TexCreate_ShaderResource | TexCreate_UAV), TEXT("UniVolumeMoments"));   // D-251
	FRDGTextureRef VarTex = GraphBuilder.CreateTexture(FRDGTextureDesc::Create2D(MarchSize, PF_R32_FLOAT, FClearValueBinding::Black, TexCreate_ShaderResource | TexCreate_UAV), TEXT("UniVolumeVariance"));   // D-251
	// D-251 / D-246: the resolve's compression knee at the displayed brightness: radiance x the output
	// pixel's solid angle at the centre (1 / FocalPx^2) x scene colour's scale and pre-exposure.
	const float ResolveExp = FMath::Max(F.SceneColourScale * PreExposure, 1.0e-30f) / FMath::Max(FMath::Square(float(OutRect.Width()) * 0.5f / TanX), 1.0e-30f);

	// D-184: temporal slicing. With a usable history (same march size, consecutive frames, no
	// camera jump) the march marches one pixel of every 2 x 2 block into the fresh textures and
	// the reconstruct pass fills the frame's volume from them and the reprojected history.
	// Without it every pixel is marched straight into the frame's volume (which becomes the
	// history). Debug views march every pixel.
	const bool bTemporalOn = CVarUniVolumeTemporal.GetValueOnRenderThread() != 0 && VolDebugMode == 0u && MarchSize.X >= 4 && MarchSize.Y >= 4;
	const bool bHistory = bTemporalHave && TemporalVolume.IsValid() && TemporalSlices.IsValid() && TemporalDepth.IsValid() && TemporalAge.IsValid() && TemporalMoments.IsValid()   // D-251
		&& TemporalAge->GetDesc().Format == PF_G16R16F   // D-246: two ages
		&& TemporalBeforeTSR == bBeforeTSR;              // D-246: the placement changed (the CVar): the history's view rect is another's
	// D-215: a new march size (the auto budget's level, D-200) keeps the history, reprojected at
	// its own size, within 2x either way: re-marching every pixel there (16x the rays at 1/16)
	// made the frame the auto budget changed level a 100+ ms spike.
	const bool bSizeNear = TemporalSize.X > 0 && TemporalSize.Y > 0 && MarchSize.X * 2 >= TemporalSize.X && MarchSize.X <= 2 * TemporalSize.X && MarchSize.Y * 2 >= TemporalSize.Y && MarchSize.Y <= 2 * TemporalSize.Y;
	// D-305: frames skipped by daylight since the history's do not break it: what it holds is the
	// far glow (parsecs and beyond), which a camera on a planet does not move against, and the
	// view's turn is reprojected through the history's own basis; the clamp to the fresh samples
	// corrects what changed. Resuming at dusk is then a sliced frame, not a full march (D-215).
	const bool bFollows = F.FrameNumber == TemporalLastFrame + 1 || (bTemporalDayGap && F.FrameNumber > TemporalLastFrame);
	const bool bSlice = bTemporalOn && bHistory && bSizeNear && F.bCameraStepValid && bFollows;
	// D-209: why a frame was not sliced (uu.Perf), first reason only.
	const int32 NoSlice = !bTemporalOn ? 5 : !bHistory ? 6 : !bSizeNear ? 7 : !F.bCameraStepValid ? 8 : F.FrameNumber == TemporalLastFrame ? 9 : 10;
	// D-208: the interleave from how far the image moves a frame (march pixels): the view's turn,
	// plus the camera's step over the nearest marched structure's distance.
	uint32 Interleave = 2u;
	if (bSlice)
	{
		const float ThetaPix = 2.0f * TanX / float(FMath::Max(MarchSize.X, 1));
		const FVector3f Fw(UniAxis(F, View.GetViewDirection())), Rt(UniAxis(F, View.GetViewRight()));
		const float Turn = FMath::Max(FVector3f::CrossProduct(Fw, TemporalPrevForward).Size(), FVector3f::CrossProduct(Rt, TemporalPrevRight).Size());
		const float StepCm = F.CameraStepCm.Size();
		const float Move = StepCm > 0.0f ? (F.VolumeNearCm > 0.0f ? StepCm / F.VolumeNearCm : 1.0e9f) : 0.0f;
		const float MotionPx = (Turn + Move) / FMath::Max(ThetaPix, 1.0e-9f);
		Interleave = UniHlsl::Uni_TemporalInterleave(MotionPx, uint32(FMath::Clamp(CVarUniVolumeInterleave.GetValueOnRenderThread(), 2, 4)));
	}
	const uint32 Phase = bSlice ? UniHlsl::Uni_TemporalPack(++TemporalStep, Interleave) : 0u;
	// D-240: the march's view jittered (not VV: the far cache snapshots it, and its texels are
	// kept without accumulation), its shift moving by the golden ratio with each sample a pixel
	// takes (one per N x N sliced frames, one a frame otherwise); the reconstruct accumulates.
	UniCore::FVolumeViewGPU VM = VV;
	const bool bJitter = CVarUniVolumeJitter.GetValueOnRenderThread() != 0 && VolDebugMode == 0u;
	if (bJitter)
	{
		const uint64 Nn = bSlice ? uint64(Interleave) : 1u;
		const uint64 Kj = bSlice ? uint64(TemporalStep) / (Nn * Nn) : uint64(F.FrameNumber);
		VM.MarchFlags |= UniHlsl::UNI_VOL_JITTER_FLAG;
		VM.JitterShift = float(FMath::Fmod(double(Kj) * 0.6180339887498949, 1.0));
	}
	const float MaxSamples = bJitter ? FMath::Max(CVarUniVolumeAccumulate.GetValueOnRenderThread(), 1.0f) : 1.0f;
	const UniHlsl::uint2 SliceOff = UniHlsl::Uni_TemporalOffset(Phase);
	const FUintVector2 SliceOffset(SliceOff.x, SliceOff.y);
	FRDGTextureRef MarchVol = VolumeTex, MarchSlices = Slices, MarchDepth = DepthTex;
	if (bSlice)
	{
		MarchVol = GraphBuilder.CreateTexture(FRDGTextureDesc::Create2D(MarchSize, PF_A32B32G32R32F, FClearValueBinding::Black, TexCreate_ShaderResource | TexCreate_UAV), TEXT("UniVolumeFresh"));
		MarchSlices = GraphBuilder.CreateTexture(FRDGTextureDesc::Create2DArray(MarchSize, PF_R16F, FClearValueBinding::White, TexCreate_ShaderResource | TexCreate_UAV, UniGpuLayout::VolumeSlices), TEXT("UniVolumeFreshSlices"));
		MarchDepth = GraphBuilder.CreateTexture(FRDGTextureDesc::Create2D(MarchSize, PF_G32R32F, FClearValueBinding::Black, TexCreate_ShaderResource | TexCreate_UAV), TEXT("UniVolumeFreshDepth"));
	}
	{
		FUniVolumeMarchCS::FParameters* P = GraphBuilder.AllocParameters<FUniVolumeMarchCS::FParameters>();
		FillCommon(P->Common, MarchCarriers, VM);   // D-240: jittered
		P->InvDeviceZToWorldZTransform = FVector4f(View.InvDeviceZToWorldZTransform);
		P->MarchToDepthUV = MarchToDepthUV;
		P->SceneDepthTexture = SceneDepth;
		P->SceneDepthSampler = PointClamp;
		P->MarchSize = FUintVector2(uint32(MarchSize.X), uint32(MarchSize.Y));
		P->DebugMode = VolDebugMode;
		P->DebugLogLo = CVarUniVolumeDebugLogLo.GetValueOnRenderThread();
		P->WebDebugMode = uint32(FMath::Max(WebDebug, 1));
		P->WebDebugDepthCm = float(double(FMath::Max(CVarUniWebDebugDepth.GetValueOnRenderThread(), 0.1f)) * 3.0856775814913673e24);
		P->WebDebugThreshold = FMath::Max(CVarUniWebDebugThreshold.GetValueOnRenderThread(), 1.0e-3f);
		P->WebDebugOpacity = FMath::Max(CVarUniWebDebugOpacity.GetValueOnRenderThread(), 0.0f);
		P->bSliceMarch = bSlice ? Interleave : 0u;   // D-208: N (2..4)
		P->SliceOffset = SliceOffset;
		P->TemporalPhaseMarch = Phase;   // D-247
		// D-246: before TSR the rays take the view's jitter, so they land where the jittered depth
		// is (render pixels, then march pixels; the jitter moves content by +J: the ray of pixel p
		// is the unjittered one at p - J). The stored pixel stays its centre's.
		P->RayJitterPx = bBeforeTSR ? FVector2f(-JitterPx.X * float(MarchSize.X) / float(FMath::Max(OutRect.Width(), 1)), -JitterPx.Y * float(MarchSize.Y) / float(FMath::Max(OutRect.Height(), 1))) : FVector2f::ZeroVector;
		// D-251: a frame marched in full starts the luminance moments (sliced, the reconstruct writes them).
		P->bWriteMoments = bSlice ? 0u : 1u;
		P->MarchExposure = ResolveExp;
		P->OutMoments = GraphBuilder.CreateUAV(MomTex);
		FillFar(P->Far);   // D-228
		P->OutVolume = GraphBuilder.CreateUAV(MarchVol);
		P->OutSlices = GraphBuilder.CreateUAV(MarchSlices);
		P->OutDepth = GraphBuilder.CreateUAV(MarchDepth);
		TShaderMapRef<FUniVolumeMarchCS> CS(GetGlobalShaderMap(View.GetFeatureLevel()));
		const FIntPoint Grid = bSlice ? FIntPoint(FMath::DivideAndRoundUp(MarchSize.X, int32(Interleave)), FMath::DivideAndRoundUp(MarchSize.Y, int32(Interleave))) : MarchSize;
		TemporalInterleave = bSlice ? Interleave : 1u;
		Stats.VolumeMarchWidth = uint32(MarchSize.X);
		Stats.VolumeMarchHeight = uint32(MarchSize.Y);
		Stats.VolumeMarchRays = uint32(Grid.X) * uint32(Grid.Y);
		Stats.VolumeMarchFlags = (bPerPixelBackground ? 1u : 0u) | (bSlice ? 2u : 0u) | ((bSlice ? Interleave : 1u) << 8);
		Stats.VolumeSliceCounts[bSlice ? int32(Interleave) : NoSlice].fetch_add(1u);
		// D-196: ProfileGPU shows scopes (not pass names): the scope says what was marched.
		RDG_EVENT_SCOPE(GraphBuilder, "%s", bPerPixelBackground ? TEXT("Uni.Volume.March+Background") : (FarD.bUse ? TEXT("Uni.Volume.March (near: far cache on)") : TEXT("Uni.Volume.March")));
		FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("Uni.Volume.March %dx%d, %d carriers%s%s", MarchSize.X, MarchSize.Y, MarchCarriers.Num(), bPerPixelBackground ? TEXT(" (with the background)") : TEXT(""), bSlice ? (Interleave == 4u ? TEXT(", 1/16 sliced") : (Interleave == 3u ? TEXT(", 1/9 sliced") : TEXT(", 1/4 sliced"))) : TEXT("")), CS, P, FComputeShaderUtils::GetGroupCount(Grid, 8));
	}
	if (bSlice)
	{
		FUniVolumeReconstructCS::FParameters* P = GraphBuilder.AllocParameters<FUniVolumeReconstructCS::FParameters>();
		FillCommon(P->Common, MarchCarriers, VM);
		P->InvDeviceZToWorldZTransform = FVector4f(View.InvDeviceZToWorldZTransform);
		P->MarchToDepthUV = MarchToDepthUV;
		P->SceneDepthTexture = SceneDepth;
		P->SceneDepthSampler = PointClamp;
		P->MarchSize = FUintVector2(uint32(MarchSize.X), uint32(MarchSize.Y));
		P->HistSize = FUintVector2(uint32(TemporalSize.X), uint32(TemporalSize.Y));   // D-215
		P->PrevForward = TemporalPrevForward; P->PrevTanX = TemporalPrevTanX;
		P->PrevRight = TemporalPrevRight; P->PrevTanY = TemporalPrevTanY;
		P->PrevUp = TemporalPrevUp; P->TemporalPhase = Phase;
		P->CamStep = F.CameraStepCm; P->bHistory = 1u;
		P->PrevWarpVelBeta = TemporalPrevWarp;   // D-190
		P->TemporalClamp = FVector4f(CVarUniVolumeTemporalClamp.GetValueOnRenderThread() != 0 ? 1.0f : 0.0f,
			FMath::Max(CVarUniVolumeTemporalTightPx.GetValueOnRenderThread(), 0.01f), FMath::Max(CVarUniVolumeTemporalMaxPx.GetValueOnRenderThread(), 0.0f), 0.0f);   // D-194
		P->MaxSamples = MaxSamples;   // D-240
		// D-246: the resolve's compression knee at the displayed brightness: radiance x the
		// output pixel's solid angle at the centre (1 / FocalPx^2) x scene colour's scale and
		// pre-exposure, its brightest channel (Uni_ResolveCompress).
		P->bCloudResolve = bCloudResolve ? 1u : 0u;
		P->ResolveExposure = ResolveExp;
		P->HistFarSign = int32(FarD.HistSign);   // D-228: the history converted once at a switch
		FillFar(P->Far);
		P->FreshVolume = MarchVol; P->FreshSlices = MarchSlices; P->FreshDepth = MarchDepth;
		P->HistVolume = GraphBuilder.RegisterExternalTexture(TemporalVolume, TEXT("UniVolumeHistory"));
		P->HistSlices = GraphBuilder.RegisterExternalTexture(TemporalSlices, TEXT("UniVolumeHistorySlices"));
		P->HistDepth = GraphBuilder.RegisterExternalTexture(TemporalDepth, TEXT("UniVolumeHistoryDepth"));
		P->HistAge = GraphBuilder.RegisterExternalTexture(TemporalAge, TEXT("UniVolumeHistoryAge"));   // D-240
		P->OutVolume = GraphBuilder.CreateUAV(VolumeTex);
		P->OutSlices = GraphBuilder.CreateUAV(Slices);
		P->OutDepth = GraphBuilder.CreateUAV(DepthTex);
		P->OutAge = GraphBuilder.CreateUAV(AgeTex);
		P->HistMoments = GraphBuilder.RegisterExternalTexture(TemporalMoments, TEXT("UniVolumeHistoryMoments"));   // D-251
		P->OutMoments = GraphBuilder.CreateUAV(MomTex);
		P->OutVariance = GraphBuilder.CreateUAV(VarTex);
		TShaderMapRef<FUniVolumeReconstructCS> CS(GetGlobalShaderMap(View.GetFeatureLevel()));
		RDG_EVENT_SCOPE(GraphBuilder, "Uni.Volume.Reconstruct");   // D-196
		FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("Uni.Volume.Reconstruct %dx%d", MarchSize.X, MarchSize.Y), CS, P, FComputeShaderUtils::GetGroupCount(MarchSize, 8));
	}
	// D-240: a frame marched in full holds one sample a pixel (the reconstruct writes the age otherwise).
	if (!bSlice) { AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(AgeTex), FLinearColor(1.0f, 1.0f, 1.0f, 1.0f)); }
	// D-184: this frame's volume is the next frame's history.
	if (bTemporalOn)
	{
		GraphBuilder.QueueTextureExtraction(VolumeTex, &TemporalVolume);
		GraphBuilder.QueueTextureExtraction(Slices, &TemporalSlices);
		GraphBuilder.QueueTextureExtraction(DepthTex, &TemporalDepth);
		GraphBuilder.QueueTextureExtraction(AgeTex, &TemporalAge);   // D-240
		GraphBuilder.QueueTextureExtraction(MomTex, &TemporalMoments);   // D-251
		TemporalSize = MarchSize;
		TemporalPrevForward = FVector3f(UniAxis(F, View.GetViewDirection()));
		TemporalPrevRight = FVector3f(UniAxis(F, View.GetViewRight()));
		TemporalPrevUp = FVector3f(UniAxis(F, View.GetViewUp()));
		TemporalPrevTanX = TanX;
		TemporalPrevTanY = TanY;
		TemporalLastFrame = F.FrameNumber;
		bTemporalDayGap = false;   // D-305
		TemporalPrevWarp = WarpVelBetaOf(F);   // D-190
		TemporalPhase = Phase;
		TemporalBeforeTSR = bBeforeTSR;   // D-246
		bTemporalHave = true;
	}
	else
	{
		bTemporalHave = false;
	}

	// D-251: the resolved volume denoised for the composite (the history keeps the resolve's): a-trous
	// passes at steps 1, 2, 4, ..., ping-ponged, each pixel's variance from the resolve.
	FRDGTextureRef ShownVolume = VolumeTex;
	const int32 DenoiseIters = (bCloudResolve && bSlice) ? FMath::Clamp(CVarUniVolumeDenoise.GetValueOnRenderThread(), 0, 5) : 0;
	if (DenoiseIters > 0)
	{
		RDG_EVENT_SCOPE(GraphBuilder, "Uni.Volume.Denoise");
		FRDGTextureRef CIn = VolumeTex, VIn = VarTex;
		TShaderMapRef<FUniVolumeDenoiseCS> CS(GetGlobalShaderMap(View.GetFeatureLevel()));
		for (int32 It = 0; It < DenoiseIters; ++It)
		{
			FRDGTextureRef COut = GraphBuilder.CreateTexture(FRDGTextureDesc::Create2D(MarchSize, PF_A32B32G32R32F, FClearValueBinding::Black, TexCreate_ShaderResource | TexCreate_UAV), TEXT("UniVolumeDenoised"));
			FRDGTextureRef VOut = GraphBuilder.CreateTexture(FRDGTextureDesc::Create2D(MarchSize, PF_R32_FLOAT, FClearValueBinding::Black, TexCreate_ShaderResource | TexCreate_UAV), TEXT("UniVolumeDenoisedVariance"));
			FUniVolumeDenoiseCS::FParameters* P = GraphBuilder.AllocParameters<FUniVolumeDenoiseCS::FParameters>();
			P->MarchSize = FUintVector2(uint32(MarchSize.X), uint32(MarchSize.Y));
			P->DenoiseStep = 1u << uint32(It);
			P->DenoiseSigma = FMath::Max(CVarUniVolumeDenoiseSigma.GetValueOnRenderThread(), 0.01f);
			P->DenoiseExposure = ResolveExp;
			P->DenoiseIn = CIn;
			P->DenoiseVarIn = VIn;
			P->DenoiseDepth = DepthTex;
			P->DenoiseOut = GraphBuilder.CreateUAV(COut);
			P->DenoiseVarOut = GraphBuilder.CreateUAV(VOut);
			FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("Uni.Volume.Denoise step %d", 1 << It), CS, P, FComputeShaderUtils::GetGroupCount(MarchSize, 8));
			CIn = COut; VIn = VOut;
		}
		ShownVolume = CIn;
	}

	// 3. Composite: upsample + background, additive into the output (before the sprites).
	{
		FUniVolumeCompositePassParameters* P = GraphBuilder.AllocParameters<FUniVolumeCompositePassParameters>();
		FUniVolumeCompositeParameters& C = P->Composite;
		FillCommon(C.Common, F.VolumeCarriers, VV);
		C.InvDeviceZToWorldZTransform = FVector4f(View.InvDeviceZToWorldZTransform);
		C.MarchToDepthUV = MarchToDepthUV;
		C.SceneDepthTexture = SceneDepth;
		C.SceneDepthSampler = PointClamp;
		C.MarchSize = FUintVector2(uint32(MarchSize.X), uint32(MarchSize.Y));
		C.OutRectMinSize = FVector4f(float(OutRect.Min.X), float(OutRect.Min.Y), float(OutRect.Width()), float(OutRect.Height()));
		C.OutToDepthUV = OutToDepthUV;
		C.SceneColourScale = FVector3f(F.SceneColourScale * F.BackdropScale * PreExposure);   // D-296: the day sky's share
		C.FocalPx = float(OutRect.Width()) * 0.5f / TanX;
		C.CubeSize = bBackground ? uint32(CubeSize) : 1u;
		C.bBackground = bBackground ? 1u : 0u;
		C.BackgroundStartCm = F.BackgroundStartCm;
		C.BackgroundBlend = BackgroundBlend;   // D-159
		C.DebugMode = VolDebugMode;
		C.DebugScale = 1.0f / FMath::Max(PreExposure, 1.0e-6f);
		C.VolumeTexture = ShownVolume;   // D-251: denoised when on
		C.CubeTexture = Cube;
		C.CubePrevTexture = CubePrev;
		C.LinearClampSampler = TStaticSamplerState<SF_Bilinear, AM_Clamp, AM_Clamp, AM_Clamp>::GetRHI();
		FillFar(C.Far);   // D-228
		P->RenderTargets[0] = FRenderTargetBinding(Output.Texture, ERenderTargetLoadAction::ELoad);
		TShaderMapRef<FUniVolumeCompositeVS> VS(GetGlobalShaderMap(View.GetFeatureLevel()));
		TShaderMapRef<FUniVolumeCompositePS> PS(GetGlobalShaderMap(View.GetFeatureLevel()));
		RDG_EVENT_SCOPE(GraphBuilder, "Uni.Volume.Composite");   // D-196
		GraphBuilder.AddPass(RDG_EVENT_NAME("Uni.Volume.Composite"), P, ERDGPassFlags::Raster,
			[P, VS, PS, OutRect](FRHICommandList& RHICmdList)
			{
				RHICmdList.SetViewport(float(OutRect.Min.X), float(OutRect.Min.Y), 0.0f, float(OutRect.Max.X), float(OutRect.Max.Y), 1.0f);
				FGraphicsPipelineStateInitializer Pso;
				RHICmdList.ApplyCachedRenderTargets(Pso);
				Pso.BlendState = TStaticBlendState<CW_RGB, BO_Add, BF_One, BF_One>::GetRHI();
				Pso.RasterizerState = TStaticRasterizerState<FM_Solid, CM_None>::GetRHI();
				Pso.DepthStencilState = TStaticDepthStencilState<false, CF_Always>::GetRHI();
				Pso.BoundShaderState.VertexDeclarationRHI = GEmptyVertexDeclaration.VertexDeclarationRHI;
				Pso.BoundShaderState.VertexShaderRHI = VS.GetVertexShader();
				Pso.BoundShaderState.PixelShaderRHI = PS.GetPixelShader();
				Pso.PrimitiveType = PT_TriangleList;
				SetGraphicsPipelineState(RHICmdList, Pso, 0);
				SetShaderParameters(RHICmdList, VS, VS.GetVertexShader(), P->Composite);
				SetShaderParameters(RHICmdList, PS, PS.GetPixelShader(), P->Composite);
				RHICmdList.DrawPrimitive(0, 1, 1);
			});
	}
	OutSlices = Slices;
	Stats.VolumeCarriersLastFrame = uint32(F.VolumeCarriers.Num());
}

bool FUniRenderer::VolumeBeforeTSR_RenderThread()
{
	return CVarUniVolumeBeforeTSR.GetValueOnRenderThread() != 0;
}

bool FUniRenderer::RenderVolumeBeforeTSR_RenderThread(FRDGBuilder& GraphBuilder, const FSceneView& View, const FScreenPassRenderTarget& Output,
	FRDGTextureRef SceneDepth, const FIntRect& DepthViewRect, float PreExposure, FVector2f JitterPx)
{
	check(IsInRenderingThread());
	const FUniFrameData& F = RenderFrame;
	PreSlices = nullptr; PreBuilder = nullptr; PreView = nullptr;
	// RenderBackdrop's conditions, and the volume on (D-305: and not hidden by the day sky).
	if (F.bVolumeDaySkip) { bTemporalDayGap = bTemporalDayGap || bTemporalHave; }
	if (!VolumeBeforeTSR_RenderThread() || !UniShadersEnabled() || !F.bEnabled || F.Cells.Num() == 0 || !F.bVolume || F.bVolumeDaySkip || !Output.IsValid() || !SceneDepth) { return false; }
	TRACE_CPUPROFILER_EVENT_SCOPE(Uni_RenderVolumeBeforeTSR);
	RDG_EVENT_SCOPE(GraphBuilder, "UnifiedUniverse (before TSR)");
	FRDGTextureRef Slices = nullptr;
	FIntPoint MarchSize(1, 1);
	RenderVolume_RenderThread(GraphBuilder, View, Output, SceneDepth, DepthViewRect, PreExposure, Slices, MarchSize, true, JitterPx);
	if (!Slices) { return false; }
	PreSlices = Slices;
	PreMarchSize = MarchSize;
	PreBuilder = &GraphBuilder;
	PreView = &View;
	PreFrameRT = GFrameCounterRenderThread;
	return true;
}

void FUniRenderer::RenderBackdrop_RenderThread(FRDGBuilder& GraphBuilder, const FSceneView& View, const FScreenPassRenderTarget& SceneColor,
	FRDGTextureRef SceneDepth, const FIntRect& DepthViewRect, float PreExposure)
{
	check(IsInRenderingThread());
	const FUniFrameData& F = RenderFrame;
	if (!UniShadersEnabled() || !F.bEnabled || F.Cells.Num() == 0 || !SceneColor.IsValid() || !SceneDepth) { return; }
	TRACE_CPUPROFILER_EVENT_SCOPE(Uni_RenderBackdrop);
	RDG_EVENT_SCOPE(GraphBuilder, "UnifiedUniverse");

	FRDGBufferRef PoolBuf = RegisterPool_RenderThread(GraphBuilder);
	FRDGBufferRef CellBuf = UploadStructured(GraphBuilder, TEXT("UniCells"), F.Cells);

	FRDGBufferRef SpriteBuf = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(UniGpuLayout::SpriteBytes, UniGpuLayout::MaxSprites), TEXT("UniSprites"));
	FRDGBufferDesc ArgsDesc = FRDGBufferDesc::CreateIndirectDesc<FRHIDrawIndirectParameters>(1);
	ArgsDesc.Usage |= EBufferUsageFlags::SourceCopy;   // D-157: the sprite count is read back for uu.Perf
	FRDGBufferRef ArgsBuf = GraphBuilder.CreateBuffer(ArgsDesc, TEXT("UniSpriteArgs"));
	FRDGBufferRef PromoteBuf = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(FUintVector2), UniGpuLayout::MaxPromote), TEXT("UniPromote"));
	FRDGBufferDesc PromoteCountDesc = FRDGBufferDesc::CreateBufferDesc(sizeof(uint32), 1);
	PromoteCountDesc.Usage |= EBufferUsageFlags::SourceCopy;
	FRDGBufferRef PromoteCountBuf = GraphBuilder.CreateBuffer(PromoteCountDesc, TEXT("UniPromoteCount"));

	FRDGBufferUAVRef ArgsUAV = GraphBuilder.CreateUAV(ArgsBuf, PF_R32_UINT);
	FRDGBufferUAVRef PromoteCountUAV = GraphBuilder.CreateUAV(PromoteCountBuf, PF_R32_UINT);
	AddClearUAVPass(GraphBuilder, ArgsUAV, 0u);          // the shader writes args[0] = 6
	AddClearUAVPass(GraphBuilder, PromoteCountUAV, 0u);

	// System activations (D-142): indices, records and a count, read back through a ring.
	FRDGBufferDesc ActIndexDesc = FRDGBufferDesc::CreateStructuredDesc(sizeof(FUintVector2), UniGpuLayout::MaxActivate);
	ActIndexDesc.Usage |= EBufferUsageFlags::SourceCopy;
	FRDGBufferRef ActIndexBuf = GraphBuilder.CreateBuffer(ActIndexDesc, TEXT("UniActivate"));
	FRDGBufferDesc ActRecordDesc = FRDGBufferDesc::CreateStructuredDesc(UniGpuLayout::ObjectBytes, UniGpuLayout::MaxActivate);
	ActRecordDesc.Usage |= EBufferUsageFlags::SourceCopy;
	FRDGBufferRef ActRecordBuf = GraphBuilder.CreateBuffer(ActRecordDesc, TEXT("UniActivateRecord"));
	FRDGBufferDesc ActCountDesc = FRDGBufferDesc::CreateBufferDesc(sizeof(uint32), 1);
	ActCountDesc.Usage |= EBufferUsageFlags::SourceCopy;
	FRDGBufferRef ActCountBuf = GraphBuilder.CreateBuffer(ActCountDesc, TEXT("UniActivateCount"));
	FRDGBufferUAVRef ActCountUAV = GraphBuilder.CreateUAV(ActCountBuf, PF_R32_UINT);
	AddClearUAVPass(GraphBuilder, ActCountUAV, 0u);
	AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(ActIndexBuf), 0u);
	AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(ActRecordBuf), 0u);

	// D-193: finished pick / query readbacks; this frame's pick (once per frame: the first view
	// drawing it) needs each sprite's source from the project pass.
	CollectApiReadbacks_RenderThread();
	if (PickRing.Num() == 0) { for (int32 I = 0; I < 3; ++I) { PickRing.Add(MakeShared<FPickReadback>()); } }
	TSharedPtr<FPickReadback> PickSlot;
	if (F.PickRequestId != 0 && F.FrameNumber != LastPickFrame)
	{
		for (const TSharedPtr<FPickReadback>& R : PickRing) { if (!R->bPending) { PickSlot = R; break; } }
	}
	const bool bPick = PickSlot.IsValid();
	FRDGBufferRef SpriteSourceBuf = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(FUintVector2), bPick ? UniGpuLayout::MaxSprites : 1u), TEXT("UniSpriteSource"));
	if (!bPick) { AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(SpriteSourceBuf), 0u); }   // bound, never written

	// D-223: the project pass sorts the sprites into the quads' list (their draw arguments) and
	// the splat path's list (its count). Off: 1-element lists, bound and cleared, never written.
	const bool bSplat = CVarUniSpriteSplat.GetValueOnRenderThread() != 0;
	const uint32 SplatSlots = bSplat ? UniGpuLayout::MaxSprites : 1u;
	FRDGBufferRef QuadIndexBuf = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), SplatSlots), TEXT("UniQuadIndex"));
	FRDGBufferRef SplatIndexBuf = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), SplatSlots), TEXT("UniSplatIndex"));
	FRDGBufferRef QuadArgsBuf = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateIndirectDesc<FRHIDrawIndirectParameters>(1), TEXT("UniQuadArgs"));
	FRDGBufferRef SplatCountBuf = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateBufferDesc(sizeof(uint32), 1), TEXT("UniSplatCount"));
	FRDGBufferUAVRef QuadArgsUAV = GraphBuilder.CreateUAV(QuadArgsBuf, PF_R32_UINT);
	FRDGBufferUAVRef SplatCountUAV = GraphBuilder.CreateUAV(SplatCountBuf, PF_R32_UINT);
	AddClearUAVPass(GraphBuilder, QuadArgsUAV, 0u);
	AddClearUAVPass(GraphBuilder, SplatCountUAV, 0u);
	if (!bSplat)
	{
		AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(QuadIndexBuf), 0u);
		AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(SplatIndexBuf), 0u);
	}

	// Planet records (D-143) into the reserved pool tail, before the project pass reads them.
	if (F.DynamicRecords.Num() > 0)
	{
		const int32 N = FMath::Min(F.DynamicRecords.Num(), int32(UniGpuLayout::DynamicPoolSlots));
		TArray<uint32> Index;
		TArray<UniCore::FObjectGPU> Records;
		Index.SetNumUninitialized(N);
		Records.Append(F.DynamicRecords.GetData(), N);
		for (int32 I = 0; I < N; ++I) { Index[I] = UniGpuLayout::DynamicPoolBase + uint32(I); }
		FUniScatterCS::FParameters* P = GraphBuilder.AllocParameters<FUniScatterCS::FParameters>();
		P->InScatterIndex = GraphBuilder.CreateSRV(UploadStructured(GraphBuilder, TEXT("UniDynamicIndex"), Index));
		P->InScatterRecord = GraphBuilder.CreateSRV(UploadStructured(GraphBuilder, TEXT("UniDynamicRecord"), Records));
		P->OutPool = GraphBuilder.CreateUAV(PoolBuf);
		P->NumWrites = uint32(N);
		TShaderMapRef<FUniScatterCS> CS(GetGlobalShaderMap(View.GetFeatureLevel()));
		FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("Uni.Systems.PlanetRecords %d", N), CS, P, FIntVector(FMath::DivideAndRoundUp(N, 64), 1, 1));
	}

	// View basis and projection from the engine view. Camera-relative render positions are
	// translated-world positions (PreViewTranslation = -origin) in the universe's axes, which turn
	// against the world's by the frame's yaw (D-299: UniAxis, UniToWorldMatrix).
	const FVector3f Forward(UniAxis(F, View.GetViewDirection()));
	const FVector3f Right(UniAxis(F, View.GetViewRight()));
	const FVector3f Up(UniAxis(F, View.GetViewUp()));
	// The pass runs after TSR: use the UNJITTERED projection, or stars wobble by the TAA jitter.
	const FMatrix Proj = View.ViewMatrices.ComputeProjectionNoAAMatrix();
	const float TanX = 1.0f / float(Proj.M[0][0]);
	const float TanY = 1.0f / float(Proj.M[1][1]);
	const FIntRect OutRect = SceneColor.ViewRect;
	const float PixelsPerRadian = float(OutRect.Width()) * 0.5f / TanX;
	const float LimitingMag = 6.5f + FMath::Clamp(F.DeltaMag, -5.0f, 5.0f);   // UNI_M_REF + dm (UniPhotometry.ush)
	Stats.ThetaPixelLastFrame = 1.0f / PixelsPerRadian;

	{
		FUniProjectCS::FParameters* P = GraphBuilder.AllocParameters<FUniProjectCS::FParameters>();
		P->InCells = GraphBuilder.CreateSRV(CellBuf);
		P->InPool = GraphBuilder.CreateSRV(PoolBuf);
		P->OutSprites = GraphBuilder.CreateUAV(SpriteBuf);
		P->OutDrawArgs = ArgsUAV;
		P->OutPromote = GraphBuilder.CreateUAV(PromoteBuf);
		P->OutPromoteCount = PromoteCountUAV;
		P->OutActivate = GraphBuilder.CreateUAV(ActIndexBuf);
		P->OutActivateRecord = GraphBuilder.CreateUAV(ActRecordBuf);
		P->OutActivateCount = ActCountUAV;
		P->OutSpriteSource = GraphBuilder.CreateUAV(SpriteSourceBuf);   // D-193
		P->WriteSpriteSource = bPick ? 1u : 0u;
		P->InHandoffs = GraphBuilder.CreateSRV(UploadStructured(GraphBuilder, TEXT("UniCarrierHandoffs"), F.CarrierHandoffs));   // D-196
		P->NumHandoffs = uint32(F.CarrierHandoffs.Num());
		P->SplatMode = bSplat ? 1u : 0u;   // D-223
		P->OutQuadIndex = GraphBuilder.CreateUAV(QuadIndexBuf);
		P->OutQuadArgs = QuadArgsUAV;
		P->OutSplatIndex = GraphBuilder.CreateUAV(SplatIndexBuf);
		P->OutSplatCount = SplatCountUAV;
		P->NumCells = uint32(F.Cells.Num());
		P->MaxSprites = UniGpuLayout::MaxSprites;
		P->MaxPromote = UniGpuLayout::MaxPromote;
		P->MaxActivate = UniGpuLayout::MaxActivate;
		P->SystemArchetypeMask = F.SystemArchetypeMask;
		P->WarpAmount = FMath::Clamp(F.WarpAmount, 0.0f, 1.0f);   // D-187
		P->WarpVelBeta = WarpVelBetaOf(F);   // D-190
		P->WarpDopplerKQ = WarpDopplerKQOf();
		P->ShiftVelAmount = ShiftVelAmountOf(F);   // D-230
		P->ShiftKBoost = FVector4f(F.ShiftK, F.ShiftBoostFrom, F.ShiftBoost, 0.0f);   // D-268
		P->ArrivalFrames = FMath::Max(CVarUniWarpArrival.GetValueOnRenderThread(), 0.0f);
		P->DiscArchetypeMask = F.DiscArchetypeMask;   // D-183
		P->FixedDiscSeeds = FUintVector4(F.FixedDiscSeeds[0], F.FixedDiscSeeds[1], F.FixedDiscSeeds[2], F.FixedDiscSeeds[3]);
		P->NucleusArchetypeMask = F.NucleusArchetypeMask;   // D-272
		P->NucleusParams = F.NucleusParams;
		P->NucleusHandSeed = F.NucleusHandSeed;   // D-273
		P->NucleusStyle = F.NucleusStyle;         // D-280
		P->ViewForward = Forward; P->ViewRight = Right; P->ViewUp = Up;
		P->TanHalfFovX = TanX; P->TanHalfFovY = TanY;
		P->LimitingMag = LimitingMag;
		P->CameraFraction = F.CameraFraction;
		P->ExposureMag = LimitingMag - 1.0f + F.ExposureBias;
		P->SurfaceLimit = 25.0f + FMath::Clamp(F.DeltaMag, -5.0f, 5.0f);         // UNI_MU_REF + dm
		P->ThetaPixel = 1.0f / PixelsPerRadian;
		P->SpriteCorePx = FMath::Clamp(CVarUniSpriteCorePx.GetValueOnRenderThread(), 0.25f, 16.0f);
		P->SpriteCoreSat = FMath::Max(CVarUniSpriteSaturation.GetValueOnRenderThread(), 0.0f);
		P->SpriteHaloGain = FMath::Max(CVarUniSpriteHaloGain.GetValueOnRenderThread(), 0.0f);
		P->SpriteHaloGrowthPx = FMath::Max(CVarUniSpriteHaloGrowth.GetValueOnRenderThread(), 0.0f);
		P->SpriteHaloMaxPx = FMath::Clamp(CVarUniSpriteHaloMax.GetValueOnRenderThread(), 0.0f, 64.0f);
		uint32 GroupsX = 1;
		const FIntVector Groups = WrappedGroups(uint32(F.Cells.Num()), GroupsX);
		P->DispatchGroupsX = GroupsX;
		TShaderMapRef<FUniProjectCS> CS(GetGlobalShaderMap(View.GetFeatureLevel()));
		FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("Uni.ProjectAndCull %d cells", F.Cells.Num()), CS, P, Groups);
	}

	// D-193: the pick, over the sprites just written: best score, lowest index at it, then its
	// source and record, read back through the ring.
	if (bPick)
	{
		LastPickFrame = F.FrameNumber;
		FRDGBufferRef BestBuf = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), 2), TEXT("UniPickBest"));
		FRDGBufferDesc ResultDesc = FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), UniGpuLayout::PickResultWords);
		ResultDesc.Usage |= EBufferUsageFlags::SourceCopy;
		FRDGBufferRef ResultBuf = GraphBuilder.CreateBuffer(ResultDesc, TEXT("UniPickResult"));
		AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(BestBuf), 0u);     // [0] best score bits, [1] ~index: 0 is "none"
		AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(ResultBuf), 0u);
		auto Params = [&]()
		{
			FUniPickParameters* P = GraphBuilder.AllocParameters<FUniPickParameters>();
			P->InCells = GraphBuilder.CreateSRV(CellBuf);
			P->InPool = GraphBuilder.CreateSRV(PoolBuf);
			P->InSprites = GraphBuilder.CreateSRV(SpriteBuf);
			P->InSpriteSource = GraphBuilder.CreateSRV(SpriteSourceBuf);
			P->InDrawArgs = GraphBuilder.CreateSRV(ArgsBuf, PF_R32_UINT);
			P->OutPickBest = GraphBuilder.CreateUAV(BestBuf);
			P->OutPickResult = GraphBuilder.CreateUAV(ResultBuf);
			P->MaxSprites = UniGpuLayout::MaxSprites;
			P->CursorNdc = F.PickCursorNdc;
			P->HalfViewPx = FVector2f(float(OutRect.Width()) * 0.5f, float(OutRect.Height()) * 0.5f);
			P->PixelsPerRadian = PixelsPerRadian;
			P->PickMinPx = FMath::Max(F.PickMinPx, 0.5f);
			return P;
		};
		const FIntVector SpriteGroups(int32(FMath::DivideAndRoundUp(UniGpuLayout::MaxSprites, 64u)), 1, 1);
		TShaderMapRef<FUniPickScoreCS> ScoreCS(GetGlobalShaderMap(View.GetFeatureLevel()));
		TShaderMapRef<FUniPickSelectCS> SelectCS(GetGlobalShaderMap(View.GetFeatureLevel()));
		TShaderMapRef<FUniPickResolveCS> ResolveCS(GetGlobalShaderMap(View.GetFeatureLevel()));
		FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("Uni.Pick.Score"), ScoreCS, Params(), SpriteGroups);
		FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("Uni.Pick.Select"), SelectCS, Params(), SpriteGroups);
		FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("Uni.Pick.Resolve"), ResolveCS, Params(), FIntVector(1, 1, 1));
		if (!PickSlot->Result.IsValid()) { PickSlot->Result = MakeUnique<FRHIGPUBufferReadback>(TEXT("UniPickReadback")); }
		AddEnqueueCopyPass(GraphBuilder, PickSlot->Result.Get(), ResultBuf, UniGpuLayout::PickResultWords * sizeof(uint32));
		PickSlot->FrameNumber = F.FrameNumber;
		PickSlot->RequestId = F.PickRequestId;
		PickSlot->bPending = true;
	}

	// Promotion candidates: count readback (ring of 3, never waited on).
	if (PromoteRing.Num() == 0) { for (int32 I = 0; I < 3; ++I) { PromoteRing.Add(MakeShared<FPromoteReadback>()); } }
	for (const TSharedPtr<FPromoteReadback>& R : PromoteRing)
	{
		if (R->bPending && R->Count->IsReady() && R->Args->IsReady())
		{
			const uint32* Ptr = static_cast<const uint32*>(R->Count->Lock(sizeof(uint32)));   // render thread only (lesson #24)
			Stats.PromoteCandidatesLastFrame = Ptr ? *Ptr : 0u;
			R->Count->Unlock();
			const uint32* Args = static_cast<const uint32*>(R->Args->Lock(sizeof(FRHIDrawIndirectParameters)));
			Stats.SpritesLastFrame = Args ? FMath::Min(Args[1], UniGpuLayout::MaxSprites) : 0u;   // {vertices, instances, 0, 0}
			R->Args->Unlock();
			R->bPending = false;
		}
	}
	{
		TSharedPtr<FPromoteReadback>& R = PromoteRing[PromoteRingNext];
		if (!R->bPending)
		{
			if (!R->Count.IsValid()) { R->Count = MakeUnique<FRHIGPUBufferReadback>(TEXT("UniPromoteCountReadback")); }
			if (!R->Args.IsValid()) { R->Args = MakeUnique<FRHIGPUBufferReadback>(TEXT("UniSpriteArgsReadback")); }
			AddEnqueueCopyPass(GraphBuilder, R->Count.Get(), PromoteCountBuf, sizeof(uint32));
			AddEnqueueCopyPass(GraphBuilder, R->Args.Get(), ArgsBuf, sizeof(FRHIDrawIndirectParameters));
			R->bPending = true;
			PromoteRingNext = (PromoteRingNext + 1) % PromoteRing.Num();
		}
	}

	// System activations: collect finished readbacks (never waited on), then enqueue this frame's.
	if (ActivateRing.Num() == 0) { for (int32 I = 0; I < 4; ++I) { ActivateRing.Add(MakeShared<FActivateReadback>()); } }
	for (const TSharedPtr<FActivateReadback>& R : ActivateRing)
	{
		if (!R->bPending || !R->Count->IsReady() || !R->Index->IsReady() || !R->Records->IsReady()) { continue; }
		const uint32* CountPtr = static_cast<const uint32*>(R->Count->Lock(sizeof(uint32)));   // render thread only (lesson #24)
		const uint32 Count = FMath::Min(CountPtr ? *CountPtr : 0u, UniGpuLayout::MaxActivate);
		R->Count->Unlock();
		Stats.ActivationsLastReadback = Count;
		if (Count > 0)
		{
			const FUintVector2* Idx = static_cast<const FUintVector2*>(R->Index->Lock(Count * sizeof(FUintVector2)));
			TArray<FUintVector2> IdxCopy;
			IdxCopy.Append(Idx, int32(Count));
			R->Index->Unlock();
			const UniCore::FObjectGPU* Rec = static_cast<const UniCore::FObjectGPU*>(R->Records->Lock(Count * UniGpuLayout::ObjectBytes));
			FScopeLock Lock(&ActivationLock);
			for (uint32 I = 0; I < Count; ++I)
			{
				FUniActivation A;
				A.FrameNumber = R->FrameNumber;
				A.CellIndex = IdxCopy[int32(I)].X;
				A.ObjectIndex = IdxCopy[int32(I)].Y;
				A.Record = Rec[I];
				ActivationsReady.Add(A);
			}
			R->Records->Unlock();
			// Bounded: the game thread drains every frame; if it stops (paused), keep the newest.
			if (ActivationsReady.Num() > 1024) { ActivationsReady.RemoveAt(0, ActivationsReady.Num() - 1024); }
		}
		R->bPending = false;
	}
	if (F.SystemArchetypeMask != 0u)
	{
		TSharedPtr<FActivateReadback>& R = ActivateRing[ActivateRingNext];
		if (!R->bPending)
		{
			if (!R->Count.IsValid())
			{
				R->Count = MakeUnique<FRHIGPUBufferReadback>(TEXT("UniActivateCountReadback"));
				R->Index = MakeUnique<FRHIGPUBufferReadback>(TEXT("UniActivateIndexReadback"));
				R->Records = MakeUnique<FRHIGPUBufferReadback>(TEXT("UniActivateRecordReadback"));
			}
			AddEnqueueCopyPass(GraphBuilder, R->Count.Get(), ActCountBuf, sizeof(uint32));
			AddEnqueueCopyPass(GraphBuilder, R->Index.Get(), ActIndexBuf, UniGpuLayout::MaxActivate * sizeof(FUintVector2));
			AddEnqueueCopyPass(GraphBuilder, R->Records.Get(), ActRecordBuf, UniGpuLayout::MaxActivate * UniGpuLayout::ObjectBytes);
			R->FrameNumber = F.FrameNumber;
			R->bPending = true;
			ActivateRingNext = (ActivateRingNext + 1) % ActivateRing.Num();
		}
	}

	// D-193: this frame's resident query (once per frame), over the cell table and pool.
	if (F.QueryRequestId != 0 && F.FrameNumber != LastQueryFrame)
	{
		LastQueryFrame = F.FrameNumber;
		AddQuery_RenderThread(GraphBuilder, F, View.GetFeatureLevel(), CellBuf, PoolBuf);
	}

	// Volume (D-128..D-136): drawn first so sprites can read its transmittance slices. D-246: or
	// already drawn before TSR for this view in this graph (RenderVolumeBeforeTSR): its slices.
	FRDGTextureRef VolumeSlices = nullptr;
	FIntPoint MarchSize(1, 1);
	const bool bPre = PreSlices != nullptr && PreBuilder == &GraphBuilder && PreView == &View && PreFrameRT == GFrameCounterRenderThread;
	if (bPre) { VolumeSlices = PreSlices; MarchSize = PreMarchSize; }
	else if (F.bVolume && !F.bVolumeDaySkip) { RenderVolume_RenderThread(GraphBuilder, View, SceneColor, SceneDepth, DepthViewRect, PreExposure, VolumeSlices, MarchSize); }
	else if (F.bVolumeDaySkip) { bTemporalDayGap = bTemporalDayGap || bTemporalHave; }   // D-305: the day sky hides it
	PreSlices = nullptr; PreBuilder = nullptr; PreView = nullptr;   // once (the graph's references die with it)
	if (!VolumeSlices)
	{
		VolumeSlices = GraphBuilder.CreateTexture(FRDGTextureDesc::Create2DArray(FIntPoint(1, 1), PF_R16F, FClearValueBinding::White, TexCreate_ShaderResource | TexCreate_UAV, UniGpuLayout::VolumeSlices), TEXT("UniVolumeSlicesDummy"));
		AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(VolumeSlices), FLinearColor::White);
	}

	// Sprites, additive, into scene colour, tested against scene depth.
	{
		FUniSpritePassParameters* P = GraphBuilder.AllocParameters<FUniSpritePassParameters>();
		P->Sprite.InSprites = GraphBuilder.CreateSRV(SpriteBuf);
		P->Sprite.MaxSprites = UniGpuLayout::MaxSprites;
		P->Sprite.TranslatedWorldToClip = FMatrix44f(UniToWorldMatrix(F) * View.ViewMatrices.GetTranslatedViewMatrix() * Proj);   // D-299: universal axes in
		P->Sprite.ViewForward = Forward; P->Sprite.ViewRight = Right; P->Sprite.ViewUp = Up;
		P->Sprite.SpriteExtent = CVarUniSpriteExtent.GetValueOnRenderThread();
		P->Sprite.InvDeviceZToWorldZTransform = FVector4f(View.InvDeviceZToWorldZTransform);
		// Output pixel -> depth UV. After TSR the output is at display resolution and the depth at
		// internal resolution, so map the output view rect onto the depth view rect.
		const FIntPoint DepthExtent = SceneDepth->Desc.Extent;
		const FVector2f Scale(float(DepthViewRect.Width()) / float(FMath::Max(OutRect.Width(), 1)) / float(DepthExtent.X),
			float(DepthViewRect.Height()) / float(FMath::Max(OutRect.Height(), 1)) / float(DepthExtent.Y));
		const FVector2f Bias(float(DepthViewRect.Min.X) / float(DepthExtent.X) - float(OutRect.Min.X) * Scale.X,
			float(DepthViewRect.Min.Y) / float(DepthExtent.Y) - float(OutRect.Min.Y) * Scale.Y);
		P->Sprite.DepthUVScaleBias = FVector4f(Scale.X, Scale.Y, Bias.X, Bias.Y);
		P->Sprite.SceneColourScale = FVector3f(F.SceneColourScale * F.BackdropScale * PreExposure);   // scene colour is pre-exposed here; D-296: the day sky's share
		P->Sprite.PixelsPerRadian = PixelsPerRadian;
		P->Sprite.HaloChroma = FMath::Clamp(CVarUniSpriteHaloChroma.GetValueOnRenderThread(), 0.0f, 4.0f);   // D-185
		P->Sprite.SpriteFloor = FMath::Max(CVarUniSpriteFloor.GetValueOnRenderThread(), 1.0e-8f);           // D-188
		P->Sprite.WarpA = FVector4f(F.bCameraStepValid ? FMath::Clamp(F.WarpAmount, 0.0f, 1.0f) : 0.0f, FMath::Max(CVarUniWarpStreakFrames.GetValueOnRenderThread(), 0.0f),
			FMath::Clamp(CVarUniWarpStreakMax.GetValueOnRenderThread(), 0.0f, 512.0f), FMath::Max(CVarUniWarpArrivalStretch.GetValueOnRenderThread(), 0.0f));   // D-187
		P->Sprite.CamStep = F.bCameraStepValid ? F.CameraStepCm : FVector3f::ZeroVector;
		P->Sprite.WarpPad = 0.0f;
		P->Sprite.WarpVelBeta = WarpVelBetaOf(F);   // D-190
		P->Sprite.MoteMode = 0u;                    // D-192: the motes are a second draw (below)
		P->Sprite.MoteCell0 = F.MoteCell[0];
		P->Sprite.MoteCell1 = F.MoteCell[1];
		P->Sprite.MoteFrac0 = F.MoteFrac[0];
		P->Sprite.MoteFrac1 = F.MoteFrac[1];
		P->Sprite.MoteScale = FVector4f(F.MoteScale.X, F.MoteScale.Y, F.MoteScale.Z, FMath::Max(CVarUniSpriteCorePx.GetValueOnRenderThread(), 0.25f) / FMath::Max(PixelsPerRadian, 1.0f));
		P->Sprite.MoteDopplerKQ = WarpDopplerKQOf();
		P->Sprite.SceneDepthTexture = SceneDepth;
		P->Sprite.SceneDepthSampler = TStaticSamplerState<SF_Point, AM_Clamp, AM_Clamp, AM_Clamp>::GetRHI();
		P->Sprite.VolumeSlices = VolumeSlices;
		P->Sprite.bVolume = F.bVolume ? 1u : 0u;
		P->Sprite.SliceLnTLo = F.VolumeView.SliceLnTLo;
		P->Sprite.SliceLnTHi = F.VolumeView.SliceLnTHi;
		P->Sprite.SliceFarCm = F.VolumeView.SliceFarCm;   // D-271
		P->Sprite.OutToMarch = FVector4f(float(MarchSize.X) / float(FMath::Max(OutRect.Width(), 1)), float(MarchSize.Y) / float(FMath::Max(OutRect.Height(), 1)),
			-float(OutRect.Min.X) * float(MarchSize.X) / float(FMath::Max(OutRect.Width(), 1)), -float(OutRect.Min.Y) * float(MarchSize.Y) / float(FMath::Max(OutRect.Height(), 1)));
		P->Sprite.MarchSize = FUintVector2(uint32(MarchSize.X), uint32(MarchSize.Y));
		// D-296: through a planet's atmosphere (its clouds and air, as it composited the scene behind
		// it), and faded where its sky is bright. Without one: 1 x 1 stand-ins, bAtmo 0.
		{
			FRDGTextureRef AtmoColor = nullptr, AtmoTint = nullptr;
			FIntRect AtmoRect;
			const bool bAtmo = CVarUniSpriteAtmosphere.GetValueOnRenderThread() != 0 && QueryAtmosphere(GraphBuilder, View, AtmoColor, AtmoTint, AtmoRect);
			if (!bAtmo)
			{
				AtmoColor = GraphBuilder.CreateTexture(FRDGTextureDesc::Create2D(FIntPoint(1, 1), PF_FloatRGBA, FClearValueBinding::Black, TexCreate_ShaderResource | TexCreate_UAV), TEXT("UniNoAtmoColor"));
				AtmoTint = GraphBuilder.CreateTexture(FRDGTextureDesc::Create2D(FIntPoint(1, 1), PF_G16R16F, FClearValueBinding::Black, TexCreate_ShaderResource | TexCreate_UAV), TEXT("UniNoAtmoTint"));
				AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(AtmoColor), FLinearColor::Black);
				AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(AtmoTint), FLinearColor::Black);
				AtmoRect = FIntRect(0, 0, 1, 1);
			}
			const float Ax = float(AtmoRect.Width()) / float(FMath::Max(OutRect.Width(), 1));
			const float Ay = float(AtmoRect.Height()) / float(FMath::Max(OutRect.Height(), 1));
			P->Sprite.AtmoColor = AtmoColor;
			P->Sprite.AtmoTint = AtmoTint;
			P->Sprite.bAtmo = bAtmo ? 1u : 0u;
			P->Sprite.OutToAtmo = FVector4f(Ax, Ay, -float(OutRect.Min.X) * Ax, -float(OutRect.Min.Y) * Ay);
			P->Sprite.AtmoSize = FUintVector2(uint32(AtmoRect.Width()), uint32(AtmoRect.Height()));
			const float FadeStart = FMath::Max(CVarUniSpriteSkyFadeStart.GetValueOnRenderThread(), 0.0f);
			P->Sprite.AtmoSkyFade = FVector4f(FadeStart, FMath::Max(CVarUniSpriteSkyFadeEnd.GetValueOnRenderThread(), FadeStart + 1.0e-6f), PreExposure, 0.0f);
		}
		P->Sprite.bQuadIndex = bSplat ? 1u : 0u;   // D-223: the quads' list (the splat path draws the rest, below)
		P->Sprite.InQuadIndex = GraphBuilder.CreateSRV(QuadIndexBuf);
		P->DrawArgs = bSplat ? QuadArgsBuf : ArgsBuf;
		P->RenderTargets[0] = FRenderTargetBinding(SceneColor.Texture, ERenderTargetLoadAction::ELoad);   // a render-targetable copy (R1)

		TShaderMapRef<FUniSpriteVS> VS(GetGlobalShaderMap(View.GetFeatureLevel()));
		TShaderMapRef<FUniSpritePS> PS(GetGlobalShaderMap(View.GetFeatureLevel()));
		GraphBuilder.AddPass(RDG_EVENT_NAME("Uni.Sprites"), P, ERDGPassFlags::Raster,
			[P, VS, PS, OutRect](FRHICommandList& RHICmdList)
			{
				RHICmdList.SetViewport(float(OutRect.Min.X), float(OutRect.Min.Y), 0.0f, float(OutRect.Max.X), float(OutRect.Max.Y), 1.0f);
				FGraphicsPipelineStateInitializer Pso;
				RHICmdList.ApplyCachedRenderTargets(Pso);
				Pso.BlendState = TStaticBlendState<CW_RGB, BO_Add, BF_One, BF_One>::GetRHI();
				Pso.RasterizerState = TStaticRasterizerState<FM_Solid, CM_None>::GetRHI();
				Pso.DepthStencilState = TStaticDepthStencilState<false, CF_Always>::GetRHI();
				Pso.BoundShaderState.VertexDeclarationRHI = GEmptyVertexDeclaration.VertexDeclarationRHI;
				Pso.BoundShaderState.VertexShaderRHI = VS.GetVertexShader();
				Pso.BoundShaderState.PixelShaderRHI = PS.GetPixelShader();
				Pso.PrimitiveType = PT_TriangleList;
				SetGraphicsPipelineState(RHICmdList, Pso, 0);
				SetShaderParameters(RHICmdList, VS, VS.GetVertexShader(), P->Sprite);
				SetShaderParameters(RHICmdList, PS, PS.GetPixelShader(), P->Sprite);
				RHICmdList.DrawPrimitiveIndirect(P->DrawArgs->GetIndirectRHICallBuffer(), 0);
			});
		// D-192: the warp motes, the same shaders over UNI_MOTE_COUNT procedural instances, only
		// while a lattice slot has weight (at warp, uu.Warp.Motes on).
		if (F.bCameraStepValid && (F.MoteFrac[0].W > 0.0f || F.MoteFrac[1].W > 0.0f))
		{
			FUniSpritePassParameters* Pm = GraphBuilder.AllocParameters<FUniSpritePassParameters>();
			*Pm = *P;
			Pm->Sprite.MoteMode = 1u;
			GraphBuilder.AddPass(RDG_EVENT_NAME("Uni.WarpMotes"), Pm, ERDGPassFlags::Raster,
				[Pm, VS, PS, OutRect](FRHICommandList& RHICmdList)
				{
					RHICmdList.SetViewport(float(OutRect.Min.X), float(OutRect.Min.Y), 0.0f, float(OutRect.Max.X), float(OutRect.Max.Y), 1.0f);
					FGraphicsPipelineStateInitializer Pso;
					RHICmdList.ApplyCachedRenderTargets(Pso);
					Pso.BlendState = TStaticBlendState<CW_RGB, BO_Add, BF_One, BF_One>::GetRHI();
					Pso.RasterizerState = TStaticRasterizerState<FM_Solid, CM_None>::GetRHI();
					Pso.DepthStencilState = TStaticDepthStencilState<false, CF_Always>::GetRHI();
					Pso.BoundShaderState.VertexDeclarationRHI = GEmptyVertexDeclaration.VertexDeclarationRHI;
					Pso.BoundShaderState.VertexShaderRHI = VS.GetVertexShader();
					Pso.BoundShaderState.PixelShaderRHI = PS.GetPixelShader();
					Pso.PrimitiveType = PT_TriangleList;
					SetGraphicsPipelineState(RHICmdList, Pso, 0);
					SetShaderParameters(RHICmdList, VS, VS.GetVertexShader(), Pm->Sprite);
					SetShaderParameters(RHICmdList, PS, PS.GetPixelShader(), Pm->Sprite);
					RHICmdList.DrawPrimitive(0, 2, UniHlsl::UNI_MOTE_COUNT);
				});
		}

		// D-223: the splat path. Deposits into fixed-point buffers (luminance on a 2x grid, colour
		// at 1x, the view plus a margin), the rows gathered, then the columns gathered and
		// composited additively, as the quads are.
		if (bSplat)
		{
			RDG_EVENT_SCOPE(GraphBuilder, "Uni.Sprites.Splat");
			const int32 Pad = UniHlsl::UNI_SPLAT_PAD;
			const FUintVector2 SplatSize(uint32(OutRect.Width() + 2 * Pad), uint32(OutRect.Height() + 2 * Pad));
			const uint32 SplatTexels = SplatSize.X * SplatSize.Y;
			const int32 Tile = UniHlsl::UNI_SPLAT_TILE;
			const FUintVector2 SplatTiles(uint32(FMath::DivideAndRoundUp(int32(SplatSize.X), Tile)), uint32(FMath::DivideAndRoundUp(int32(SplatSize.Y), Tile)));
			// D-223 amendment: persistent deposit buffers and tile marks, zeroed where each frame
			// wrote them (SplatZeroCS below); created cleared, and again when the size changes.
			FRDGBufferRef LumBuf, ColBuf, TileBuf;
			if (!SplatLumBuffer.IsValid() || !SplatColBuffer.IsValid() || !SplatTileBuffer.IsValid() || SplatBufferSize != SplatSize)
			{
				LumBuf = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateBufferDesc(sizeof(uint32), 4u * SplatTexels), TEXT("UniSplatLum"));
				ColBuf = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateBufferDesc(sizeof(uint32), 3u * SplatTexels), TEXT("UniSplatCol"));
				TileBuf = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateBufferDesc(sizeof(uint32), SplatTiles.X * SplatTiles.Y), TEXT("UniSplatTiles"));
				AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(LumBuf, PF_R32_UINT), 0u);
				AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(ColBuf, PF_R32_UINT), 0u);
				AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(TileBuf, PF_R32_UINT), 0u);
				SplatLumBuffer = GraphBuilder.ConvertToExternalBuffer(LumBuf);
				SplatColBuffer = GraphBuilder.ConvertToExternalBuffer(ColBuf);
				SplatTileBuffer = GraphBuilder.ConvertToExternalBuffer(TileBuf);
				SplatBufferSize = SplatSize;
			}
			else
			{
				LumBuf = GraphBuilder.RegisterExternalBuffer(SplatLumBuffer);
				ColBuf = GraphBuilder.RegisterExternalBuffer(SplatColBuffer);
				TileBuf = GraphBuilder.RegisterExternalBuffer(SplatTileBuffer);
			}
			FRDGBufferUAVRef LumUAV = GraphBuilder.CreateUAV(LumBuf, PF_R32_UINT);
			FRDGBufferUAVRef ColUAV = GraphBuilder.CreateUAV(ColBuf, PF_R32_UINT);
			FRDGBufferUAVRef TileUAV = GraphBuilder.CreateUAV(TileBuf, PF_R32_UINT);
			FRDGBufferRef LevelBuf = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateBufferDesc(sizeof(uint32), SplatTiles.X * SplatTiles.Y), TEXT("UniSplatTileLevel"));
			FRDGBufferSRVRef LevelSRV = GraphBuilder.CreateSRV(LevelBuf, PF_R32_UINT);
			const float SplatCore = FMath::Clamp(CVarUniSpriteCorePx.GetValueOnRenderThread(), 0.25f, 16.0f);   // as the project pass takes it
			const FVector4f RectMinSize(float(OutRect.Min.X), float(OutRect.Min.Y), float(OutRect.Width()), float(OutRect.Height()));
			{
				FUniSplatCS::FParameters* Sp = GraphBuilder.AllocParameters<FUniSplatCS::FParameters>();
				Sp->InSprites = GraphBuilder.CreateSRV(SpriteBuf);
				Sp->InSplatIndex = GraphBuilder.CreateSRV(SplatIndexBuf);
				Sp->InSplatCount = GraphBuilder.CreateSRV(SplatCountBuf, PF_R32_UINT);
				Sp->OutSplatLum = LumUAV;
				Sp->OutSplatCol = ColUAV;
				Sp->OutSplatTiles = TileUAV;
				Sp->SplatTiles = SplatTiles;
				Sp->MaxSprites = UniGpuLayout::MaxSprites;
				Sp->SplatSize = SplatSize;
				Sp->OutRectMinSize = RectMinSize;
				const uint32 Groups = FMath::Min(FMath::DivideAndRoundUp(UniGpuLayout::MaxSprites, 64u), 2048u);   // each thread strides over the list
				Sp->SplatThreads = Groups * 64u;
				Sp->ViewForward = Forward;
				Sp->SceneColourScale = P->Sprite.SceneColourScale;
				Sp->InvDeviceZToWorldZTransform = P->Sprite.InvDeviceZToWorldZTransform;
				Sp->DepthUVScaleBias = P->Sprite.DepthUVScaleBias;
				Sp->SceneDepthTexture = SceneDepth;
				Sp->SceneDepthSampler = P->Sprite.SceneDepthSampler;
				Sp->VolumeSlices = VolumeSlices;
				Sp->bVolume = P->Sprite.bVolume;
				Sp->SliceLnTLo = P->Sprite.SliceLnTLo;
				Sp->SliceLnTHi = P->Sprite.SliceLnTHi;
				Sp->SliceFarCm = P->Sprite.SliceFarCm;   // D-271
				Sp->OutToMarch = P->Sprite.OutToMarch;
				Sp->MarchSize = P->Sprite.MarchSize;
				Sp->AtmoColor = P->Sprite.AtmoColor;   // D-296
				Sp->AtmoTint = P->Sprite.AtmoTint;
				Sp->bAtmo = P->Sprite.bAtmo;
				Sp->OutToAtmo = P->Sprite.OutToAtmo;
				Sp->AtmoSize = P->Sprite.AtmoSize;
				Sp->AtmoSkyFade = P->Sprite.AtmoSkyFade;
				TShaderMapRef<FUniSplatCS> CS(GetGlobalShaderMap(View.GetFeatureLevel()));
				FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("Uni.Sprites.Splat.Deposit"), CS, Sp, FIntVector(int32(Groups), 1, 1));
			}
			{
				FUniSplatTilesCS::FParameters* Tp = GraphBuilder.AllocParameters<FUniSplatTilesCS::FParameters>();
				Tp->InSplatTiles = GraphBuilder.CreateSRV(TileBuf, PF_R32_UINT);
				Tp->OutTileLevel = GraphBuilder.CreateUAV(LevelBuf, PF_R32_UINT);
				Tp->SplatTiles = SplatTiles;
				TShaderMapRef<FUniSplatTilesCS> CS(GetGlobalShaderMap(View.GetFeatureLevel()));
				FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("Uni.Sprites.Splat.Tiles"), CS, Tp,
					FIntVector(FMath::DivideAndRoundUp(int32(SplatTiles.X), 8), FMath::DivideAndRoundUp(int32(SplatTiles.Y), 8), 1));
			}
			FRDGTextureRef GatherLum = GraphBuilder.CreateTexture(FRDGTextureDesc::Create2D(FIntPoint(int32(SplatSize.X), int32(2u * SplatSize.Y)), PF_R16F, FClearValueBinding::Black, TexCreate_ShaderResource | TexCreate_UAV), TEXT("UniSplatGatherLum"));
			FRDGTextureRef GatherCol = GraphBuilder.CreateTexture(FRDGTextureDesc::Create2D(FIntPoint(int32(SplatSize.X), int32(SplatSize.Y)), PF_FloatRGBA, FClearValueBinding::Black, TexCreate_ShaderResource | TexCreate_UAV), TEXT("UniSplatGatherCol"));
			{
				FUniSplatGatherCS::FParameters* Gp = GraphBuilder.AllocParameters<FUniSplatGatherCS::FParameters>();
				Gp->InSplatLum = GraphBuilder.CreateSRV(LumBuf, PF_R32_UINT);
				Gp->InSplatCol = GraphBuilder.CreateSRV(ColBuf, PF_R32_UINT);
				Gp->OutGatherLum = GraphBuilder.CreateUAV(GatherLum);
				Gp->OutGatherCol = GraphBuilder.CreateUAV(GatherCol);
				Gp->SplatSize = SplatSize;
				Gp->SplatCorePx = SplatCore;
				Gp->InTileLevel = LevelSRV;
				Gp->SplatTiles = SplatTiles;
				TShaderMapRef<FUniSplatGatherCS> CS(GetGlobalShaderMap(View.GetFeatureLevel()));
				FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("Uni.Sprites.Splat.Gather"), CS, Gp,
					FIntVector(FMath::DivideAndRoundUp(int32(SplatSize.X), 8), FMath::DivideAndRoundUp(int32(2u * SplatSize.Y), 8), 1));
			}
			{
				FUniSplatZeroCS::FParameters* Zp = GraphBuilder.AllocParameters<FUniSplatZeroCS::FParameters>();
				Zp->InTileLevel = LevelSRV;
				Zp->OutSplatLum = LumUAV;
				Zp->OutSplatCol = ColUAV;
				Zp->OutSplatTiles = TileUAV;
				Zp->SplatSize = SplatSize;
				Zp->SplatTiles = SplatTiles;
				TShaderMapRef<FUniSplatZeroCS> CS(GetGlobalShaderMap(View.GetFeatureLevel()));
				FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("Uni.Sprites.Splat.Zero"), CS, Zp,
					FIntVector(FMath::DivideAndRoundUp(int32(SplatSize.X), 8), FMath::DivideAndRoundUp(int32(SplatSize.Y), 8), 1));
			}
			{
				FUniSplatResolvePassParameters* Rp = GraphBuilder.AllocParameters<FUniSplatResolvePassParameters>();
				Rp->Resolve.InGatherLum = GatherLum;
				Rp->Resolve.InGatherCol = GatherCol;
				Rp->Resolve.InTileLevel = LevelSRV;
				Rp->Resolve.SplatTiles = SplatTiles;
				Rp->Resolve.SplatSize = SplatSize;
				Rp->Resolve.OutRectMinSize = RectMinSize;
				Rp->Resolve.SplatCorePx = SplatCore;
				Rp->Resolve.TanHalfFov = FVector2f(TanX, TanY);
				Rp->Resolve.InvDeviceZToWorldZTransform = P->Sprite.InvDeviceZToWorldZTransform;
				Rp->Resolve.DepthUVScaleBias = P->Sprite.DepthUVScaleBias;
				Rp->Resolve.SceneDepthTexture = SceneDepth;
				Rp->Resolve.SceneDepthSampler = P->Sprite.SceneDepthSampler;
				Rp->RenderTargets[0] = FRenderTargetBinding(SceneColor.Texture, ERenderTargetLoadAction::ELoad);
				TShaderMapRef<FUniSplatResolveVS> RVS(GetGlobalShaderMap(View.GetFeatureLevel()));
				TShaderMapRef<FUniSplatResolvePS> RPS(GetGlobalShaderMap(View.GetFeatureLevel()));
				GraphBuilder.AddPass(RDG_EVENT_NAME("Uni.Sprites.Splat.Resolve"), Rp, ERDGPassFlags::Raster,
					[Rp, RVS, RPS, OutRect](FRHICommandList& RHICmdList)
					{
						RHICmdList.SetViewport(float(OutRect.Min.X), float(OutRect.Min.Y), 0.0f, float(OutRect.Max.X), float(OutRect.Max.Y), 1.0f);
						FGraphicsPipelineStateInitializer Pso;
						RHICmdList.ApplyCachedRenderTargets(Pso);
						Pso.BlendState = TStaticBlendState<CW_RGB, BO_Add, BF_One, BF_One>::GetRHI();
						Pso.RasterizerState = TStaticRasterizerState<FM_Solid, CM_None>::GetRHI();
						Pso.DepthStencilState = TStaticDepthStencilState<false, CF_Always>::GetRHI();
						Pso.BoundShaderState.VertexDeclarationRHI = GEmptyVertexDeclaration.VertexDeclarationRHI;
						Pso.BoundShaderState.VertexShaderRHI = RVS.GetVertexShader();
						Pso.BoundShaderState.PixelShaderRHI = RPS.GetPixelShader();
						Pso.PrimitiveType = PT_TriangleList;
						SetGraphicsPipelineState(RHICmdList, Pso, 0);
						SetShaderParameters(RHICmdList, RVS, RVS.GetVertexShader(), Rp->Resolve);
						SetShaderParameters(RHICmdList, RPS, RPS.GetPixelShader(), Rp->Resolve);
						RHICmdList.DrawPrimitive(0, 1, 1);
					});
			}
		}
	}
	// D-273: the near field of one black hole over everything the backdrop drew: a copy of scene colour
	// read, every pixel of the view rect written (copied outside the black hole's region).
	if (F.Lens.bActive)
	{
		RDG_EVENT_SCOPE(GraphBuilder, "Uni.Lens");
		FRDGTextureDesc CopyDesc = SceneColor.Texture->Desc;
		CopyDesc.Flags = TexCreate_ShaderResource;
		CopyDesc.ClearValue = FClearValueBinding::Black;
		FRDGTextureRef LensSrc = GraphBuilder.CreateTexture(CopyDesc, TEXT("UniLensSource"));
		AddCopyTexturePass(GraphBuilder, SceneColor.Texture, LensSrc);
		FUniLensPassParameters* Lp = GraphBuilder.AllocParameters<FUniLensPassParameters>();
		FUniLensParameters& L = Lp->Lens;
		L.InColor = LensSrc;
		L.InColorSampler = TStaticSamplerState<SF_Bilinear, AM_Clamp, AM_Clamp, AM_Clamp>::GetRHI();
		L.InExtentInv = FVector4f(1.0f / float(FMath::Max(CopyDesc.Extent.X, 1)), 1.0f / float(FMath::Max(CopyDesc.Extent.Y, 1)), 0.0f, 0.0f);
		L.OutRectMinSize = FVector4f(float(OutRect.Min.X), float(OutRect.Min.Y), float(OutRect.Width()), float(OutRect.Height()));
		L.ViewForward = Forward; L.ViewRight = Right; L.ViewUp = Up;
		L.LensPad0 = L.LensPad1 = L.LensPad2 = L.LensPad4 = 0.0f;
		L.DiscKnee = FMath::Max(CVarUniBhDiscKnee.GetValueOnRenderThread(), 0.0f);   // D-274
		L.TanHalfFov = FVector2f(TanX, TanY);
		L.FocalPx = PixelsPerRadian;   // output pixels per unit tangent at the centre
		L.MaxSteps = FMath::Clamp(F.Lens.MaxSteps, 16u, 2000u);
		L.CamRs = F.Lens.CamRs;
		L.BhDir = F.Lens.BhDir;
		L.BhDistanceCm = F.Lens.BhDistanceCm;
		L.DiscAxis = F.Lens.DiscAxis;
		L.DiscOuterX = F.Lens.DiscOuterX;
		L.DiscPeakK = F.Lens.DiscPeakK;
		L.DiscOn = F.Lens.bDisc ? 1.0f : 0.0f;
		// The radiance scale: the frame's (exposure-independent) log scale + 0.4 m_exp, x the disc's share;
		// D-276: or relative to the exposure (uu.Bh.DiscBrightness).
		const double ExposureMag = double(LimitingMag) - 1.0 + double(F.ExposureBias);
		const float Brightness = FMath::Max(CVarUniBhDiscBrightness.GetValueOnRenderThread(), 0.0f);
		const double DiscScaleD = Brightness > 0.0f ? UniCore::DiscArtScale(F.Lens.DiscPeakK, 1.0 / double(PixelsPerRadian), double(Brightness)) : FMath::Pow(10.0, F.Lens.DiscLog10Scale + 0.4 * ExposureMag);
		L.DiscScale = F.Lens.bDisc && F.Lens.DiscShare > 0.0f ? float(FMath::Min(DiscScaleD, 1.0e30) * double(F.Lens.DiscShare)) : 0.0f;
		if (Brightness > 0.0f) { L.DiscScale *= FMath::Clamp(F.Lens.DiscStyle2.X, 0.05f, 20.0f); }   // D-280: its look's brightness (art; none in the physical mode)
		{
			// D-276: the disc's look and its flow phases at this frame's time.
			UniCore::FDiscLook Lk;
			Lk.bVolume = CVarUniBhDiscVolume.GetValueOnRenderThread() != 0;
			Lk.Thickness = CVarUniBhDiscThickness.GetValueOnRenderThread();
			Lk.Opacity = CVarUniBhDiscOpacity.GetValueOnRenderThread();
			Lk.Clouds = CVarUniBhDiscClouds.GetValueOnRenderThread();
			Lk.Bands = CVarUniBhDiscBands.GetValueOnRenderThread();
			Lk.Heat = CVarUniBhDiscHeat.GetValueOnRenderThread();
			Lk.Spiral = CVarUniBhDiscSpiral.GetValueOnRenderThread();
			Lk.PeriodS = FMath::Max(CVarUniBhDiscPeriod.GetValueOnRenderThread(), 0.0f);
			Lk.CycleOrbits = CVarUniBhDiscCycle.GetValueOnRenderThread();
			Lk.Falloff = CVarUniBhDiscFalloff.GetValueOnRenderThread();
			Lk.Erosion = CVarUniBhDiscErosion.GetValueOnRenderThread();   // D-278
			Lk.MaxSamples = uint32(FMath::Clamp(CVarUniBhDiscSamples.GetValueOnRenderThread(), 8, 1024));
			// D-280: this black hole's look about those settings.
			UniHlsl::FUniBhStyle Sty{};
			Sty.SpiralMul = F.Lens.DiscStyle0.X; Sty.ThicknessMul = F.Lens.DiscStyle0.Y; Sty.OpacityMul = F.Lens.DiscStyle0.Z; Sty.CloudsMul = F.Lens.DiscStyle0.W;
			Sty.BandsMul = F.Lens.DiscStyle1.X; Sty.HeatMul = F.Lens.DiscStyle1.Y; Sty.ErosionMul = F.Lens.DiscStyle1.Z; Sty.PeriodMul = F.Lens.DiscStyle1.W;
			Sty.BrightnessMul = F.Lens.DiscStyle2.X; Sty.PaletteMix = F.Lens.DiscStyle2.Y; Sty.Palette = uint32(FMath::Clamp(F.Lens.DiscStyle2.Z, 0.0f, float(UniHlsl::UNI_BH_PALETTES - 1u)) + 0.5f); Sty.ExtentMul = F.Lens.DiscStyle2.W;
			Lk = UniCore::StyledLook(Lk, Sty);
			UniHlsl::FUniLensDisc Dl{};
			Dl.Axis = UniHlsl::float3(F.Lens.DiscAxis.X, F.Lens.DiscAxis.Y, F.Lens.DiscAxis.Z);
			UniCore::ApplyDiscLook(Dl, Lk, F.Lens.TimeS, F.Lens.DiscSeed);
			L.DiscE1 = FVector3f(Dl.E1.x, Dl.E1.y, Dl.E1.z);
			L.DiscPaletteMix = Dl.PaletteMix;   // D-280
			L.DiscVol0 = FVector4f(Dl.Thickness, Dl.Opacity, Dl.Clouds, Dl.Bands);
			L.DiscVol1 = FVector4f(Dl.Heat, Dl.Spiral, Dl.OmegaIsco, Dl.Falloff);
			L.DiscFlow = FVector4f(Dl.FlowTA, Dl.FlowTB, Dl.FlowWA, Dl.Erosion);   // D-278: w the erosion
			L.DiscSeeds = FUintVector4(Dl.SeedA, Dl.SeedB, Dl.MaxSamples, uint32(Dl.Palette + 0.5f));   // D-280: w its palette
		}
		L.SceneColourScale = FVector3f(F.SceneColourScale * PreExposure);
		// The nucleus as a point x (1 - the disc's share), in the sprites' style (Uni_PointStyle: the
		// project pass's core and glare for that intensity), its sprite held back by the project pass.
		L.PointCoreRgb = FVector3f::ZeroVector; L.PointHaloRgb = FVector3f::ZeroVector;
		L.PointCoreSigmaPx = 1.0f; L.PointHaloSigmaPx = 1.0f;
		float PointReachPx = 0.0f;
		if (F.Lens.PointAppMag < UniHlsl::UNI_BH_NONE_MAG)
		{
			UniHlsl::FUniView Vs{};
			Vs.ThetaPixel = 1.0f / PixelsPerRadian;
			Vs.CorePx = FMath::Clamp(CVarUniSpriteCorePx.GetValueOnRenderThread(), 0.25f, 16.0f);
			Vs.CoreSat = FMath::Max(CVarUniSpriteSaturation.GetValueOnRenderThread(), 0.0f);
			Vs.HaloGain = FMath::Max(CVarUniSpriteHaloGain.GetValueOnRenderThread(), 0.0f);
			Vs.HaloGrowthPx = FMath::Max(CVarUniSpriteHaloGrowth.GetValueOnRenderThread(), 0.0f);
			Vs.HaloMaxPx = FMath::Clamp(CVarUniSpriteHaloMax.GetValueOnRenderThread(), 0.0f, 64.0f);
			const float Keep = 1.0f - FMath::Clamp(F.Lens.DiscShare, 0.0f, 1.0f);
			const float Intensity = float(FMath::Pow(10.0, -0.4 * (double(F.Lens.PointAppMag) - ExposureMag))) * UniHlsl::Uni_MagFade(F.Lens.PointAppMag, LimitingMag) * UniHlsl::Uni_HorizonDimming(F.Lens.BhDistanceCm) * Keep;
			if (Intensity > 0.0f)
			{
				const UniHlsl::float4 St = UniHlsl::Uni_PointStyle(Intensity, F.Lens.PointPhysAngRad, Vs);
				const UniHlsl::float3 Col(F.Lens.PointColour.X, F.Lens.PointColour.Y, F.Lens.PointColour.Z);
				const UniHlsl::float3 Core = Col * (St.x / FMath::Max(UniHlsl::Uni_Luminance(Col), 1.0e-3f));
				L.PointCoreRgb = FVector3f(Core.x, Core.y, Core.z);
				L.PointCoreSigmaPx = St.z * PixelsPerRadian;
				if (St.y > 0.0f && St.x > 0.0f)
				{
					const UniHlsl::float3 Halo = UniHlsl::Uni_SpriteChroma(Core, FMath::Clamp(CVarUniSpriteHaloChroma.GetValueOnRenderThread(), 0.0f, 4.0f)) * (St.y / St.x);
					L.PointHaloRgb = FVector3f(Halo.x, Halo.y, Halo.z);
					L.PointHaloSigmaPx = St.w * PixelsPerRadian;
				}
				PointReachPx = 4.0f * FMath::Max(L.PointCoreSigmaPx, L.PointHaloRgb.IsZero() ? 0.0f : L.PointHaloSigmaPx) + 2.0f;
			}
		}
		L.RegionCos = FMath::Cos(FMath::Min(FMath::Max(F.Lens.RegionRad, PointReachPx / PixelsPerRadian), 3.14159265f));
		L.InvDeviceZToWorldZTransform = FVector4f(View.InvDeviceZToWorldZTransform);
		{
			const FIntPoint DepthExtent = SceneDepth->Desc.Extent;
			const FVector2f Scale(float(DepthViewRect.Width()) / float(FMath::Max(OutRect.Width(), 1)) / float(DepthExtent.X),
				float(DepthViewRect.Height()) / float(FMath::Max(OutRect.Height(), 1)) / float(DepthExtent.Y));
			const FVector2f Bias(float(DepthViewRect.Min.X) / float(DepthExtent.X) - float(OutRect.Min.X) * Scale.X,
				float(DepthViewRect.Min.Y) / float(DepthExtent.Y) - float(OutRect.Min.Y) * Scale.Y);
			L.DepthUVScaleBias = FVector4f(Scale.X, Scale.Y, Bias.X, Bias.Y);
		}
		L.SceneDepthTexture = SceneDepth;
		L.SceneDepthSampler = TStaticSamplerState<SF_Point, AM_Clamp, AM_Clamp, AM_Clamp>::GetRHI();
		{
			// D-279: the sky-only pyramid over the view rect: mip 0 the scene behind the hole
			// (premultiplied by that mask), each mip the 2 x 2 average of the one above; the pass
			// fills a ray's origin covered by the foreground from it.
			const FIntPoint SkySize(FMath::Max(OutRect.Width(), 1), FMath::Max(OutRect.Height(), 1));
			const uint32 SkyMipCount = uint32(FMath::FloorLog2(uint32(FMath::Max(SkySize.X, SkySize.Y)))) + 1u;
			FRDGTextureRef Sky = GraphBuilder.CreateTexture(FRDGTextureDesc::Create2D(SkySize, PF_FloatRGBA, FClearValueBinding::Transparent,
				TexCreate_ShaderResource | TexCreate_UAV, uint8(SkyMipCount)), TEXT("UniLensSky"));
			{
				FUniLensSkyMaskCS::FParameters* Pm = GraphBuilder.AllocParameters<FUniLensSkyMaskCS::FParameters>();
				Pm->InColor = LensSrc;
				Pm->OutRectMinSize = L.OutRectMinSize;
				Pm->TanHalfFov = L.TanHalfFov;
				Pm->BhDistanceCm = L.BhDistanceCm;
				Pm->InvDeviceZToWorldZTransform = L.InvDeviceZToWorldZTransform;
				Pm->DepthUVScaleBias = L.DepthUVScaleBias;
				Pm->SceneDepthTexture = SceneDepth;
				Pm->SceneDepthSampler = L.SceneDepthSampler;
				Pm->SkyDstSize = FUintVector2(uint32(SkySize.X), uint32(SkySize.Y));
				Pm->OutSky = GraphBuilder.CreateUAV(FRDGTextureUAVDesc(Sky, 0));
				TShaderMapRef<FUniLensSkyMaskCS> CS(GetGlobalShaderMap(View.GetFeatureLevel()));
				FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("Uni.Lens.SkyMask"), CS, Pm, FIntVector(FMath::DivideAndRoundUp(SkySize.X, 8), FMath::DivideAndRoundUp(SkySize.Y, 8), 1));
			}
			for (uint32 M = 1; M < SkyMipCount; ++M)
			{
				const FIntPoint Src(FMath::Max(SkySize.X >> (M - 1), 1), FMath::Max(SkySize.Y >> (M - 1), 1));
				const FIntPoint Dst(FMath::Max(SkySize.X >> M, 1), FMath::Max(SkySize.Y >> M, 1));
				FUniLensSkyDownCS::FParameters* Pd = GraphBuilder.AllocParameters<FUniLensSkyDownCS::FParameters>();
				Pd->InSkyMip = GraphBuilder.CreateSRV(FRDGTextureSRVDesc::CreateForMipLevel(Sky, int32(M - 1)));
				Pd->SkyDstSize = FUintVector2(uint32(Dst.X), uint32(Dst.Y));
				Pd->SkySrcSize = FUintVector2(uint32(Src.X), uint32(Src.Y));
				Pd->OutSky = GraphBuilder.CreateUAV(FRDGTextureUAVDesc(Sky, uint8(M)));
				TShaderMapRef<FUniLensSkyDownCS> CS(GetGlobalShaderMap(View.GetFeatureLevel()));
				FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("Uni.Lens.SkyMip %u", M), CS, Pd, FIntVector(FMath::DivideAndRoundUp(Dst.X, 8), FMath::DivideAndRoundUp(Dst.Y, 8), 1));
			}
			L.SkyTexture = Sky;
			L.SkySampler = TStaticSamplerState<SF_Trilinear, AM_Clamp, AM_Clamp, AM_Clamp>::GetRHI();
			L.SkyMips = SkyMipCount;
		}
		L.VolumeSlices = VolumeSlices;
		L.bVolume = F.bVolume ? 1u : 0u;
		L.SliceLnTLo = F.VolumeView.SliceLnTLo;
		L.SliceLnTHi = F.VolumeView.SliceLnTHi;
		L.SliceFarCm = F.VolumeView.SliceFarCm;
		L.OutToMarch = FVector4f(float(MarchSize.X) / float(FMath::Max(OutRect.Width(), 1)), float(MarchSize.Y) / float(FMath::Max(OutRect.Height(), 1)),
			-float(OutRect.Min.X) * float(MarchSize.X) / float(FMath::Max(OutRect.Width(), 1)), -float(OutRect.Min.Y) * float(MarchSize.Y) / float(FMath::Max(OutRect.Height(), 1)));
		L.MarchSize = FUintVector2(uint32(MarchSize.X), uint32(MarchSize.Y));
		Lp->RenderTargets[0] = FRenderTargetBinding(SceneColor.Texture, ERenderTargetLoadAction::ELoad);
		TShaderMapRef<FUniLensVS> LVS(GetGlobalShaderMap(View.GetFeatureLevel()));
		TShaderMapRef<FUniLensPS> LPS(GetGlobalShaderMap(View.GetFeatureLevel()));
		GraphBuilder.AddPass(RDG_EVENT_NAME("Uni.Lens %.3g R_s", double(F.Lens.CamRs.Size())), Lp, ERDGPassFlags::Raster,
			[Lp, LVS, LPS, OutRect](FRHICommandList& RHICmdList)
			{
				RHICmdList.SetViewport(float(OutRect.Min.X), float(OutRect.Min.Y), 0.0f, float(OutRect.Max.X), float(OutRect.Max.Y), 1.0f);
				FGraphicsPipelineStateInitializer Pso;
				RHICmdList.ApplyCachedRenderTargets(Pso);
				Pso.BlendState = TStaticBlendState<>::GetRHI();   // replace: the pass writes every pixel of the rect
				Pso.RasterizerState = TStaticRasterizerState<FM_Solid, CM_None>::GetRHI();
				Pso.DepthStencilState = TStaticDepthStencilState<false, CF_Always>::GetRHI();
				Pso.BoundShaderState.VertexDeclarationRHI = GEmptyVertexDeclaration.VertexDeclarationRHI;
				Pso.BoundShaderState.VertexShaderRHI = LVS.GetVertexShader();
				Pso.BoundShaderState.PixelShaderRHI = LPS.GetPixelShader();
				Pso.PrimitiveType = PT_TriangleList;
				SetGraphicsPipelineState(RHICmdList, Pso, 0);
				SetShaderParameters(RHICmdList, LVS, LVS.GetVertexShader(), Lp->Lens);
				SetShaderParameters(RHICmdList, LPS, LPS.GetPixelShader(), Lp->Lens);
				RHICmdList.DrawPrimitive(0, 1, 1);
			});
		Stats.LensPassesLastFrame = 1u;
	}
	else { Stats.LensPassesLastFrame = 0u; }
	Stats.CellsLastFrame = uint32(F.Cells.Num());
}

// =============================================================================================
// FUniGpuGenBackend
// =============================================================================================

struct FUniGpuGenBackend::FRequest
{
	/** One phase's progress. Separate per phase: a stale probe command must never mark the
	 *  place phase submitted (R3 in the UE review). */
	struct FPhase
	{
		std::atomic<bool> bSubmitted{ false };     // render thread: graph executed, copies enqueued
		std::atomic<bool> bCopied{ false };        // render thread: results copied into the batch
		std::atomic<bool> bCopyEnqueued{ false };  // game thread: copy command sent
		std::atomic<double> StartTime{ 0.0 };      // enqueue time, then the render thread's execution time
	};
	std::shared_ptr<UniCore::FGenBatch> Batch;
	TUniquePtr<FRHIGPUBufferReadback> CountReadback;      // probe: FTaskCountGPU per task
	TUniquePtr<FRHIGPUBufferReadback> AcceptedReadback;   // place: uint per task
	TUniquePtr<FRHIGPUBufferReadback> ObjectReadback;     // place: the read ranges, concatenated
	FPhase Probe;
	FPhase Place;
	bool bFused = false;                                  // D-207: one trip; Place tracks it, counts come back with it
};

FUniGpuGenBackend::FUniGpuGenBackend() {}
FUniGpuGenBackend::~FUniGpuGenBackend()
{
	// In-flight requests hold their own shared pointers; the render commands keep them alive.
	FlushRenderingCommands();
}

// The streamer allocates below the planet records' reserved tail (D-143).
UniCore::u32 FUniGpuGenBackend::PoolCapacity() const { return UniGpuLayout::DynamicPoolBase; }

namespace
{
	/** The textures every pass that samples a field binds (UniWebTexture.ush). */
	template <typename TParams>
	void UniFillGenTextures(FRDGBuilder& GraphBuilder, TParams* P)
	{
		FUniRenderer& R = FUniRenderer::Get();
		P->UniWebTexture = R.RegisterWebTexture_RenderThread(GraphBuilder);   // D-164
		P->UniWebSampler = TStaticSamplerState<SF_Trilinear, AM_Wrap, AM_Wrap, AM_Wrap>::GetRHI();
		P->UniGalWarpFine = R.RegisterGalaxyTexture_RenderThread(GraphBuilder, 0);   // D-179
		P->UniGalWarpLarge = R.RegisterGalaxyTexture_RenderThread(GraphBuilder, 1);
		P->UniGalDetail = R.RegisterGalaxyTexture_RenderThread(GraphBuilder, 2);
		P->UniGalShape = R.RegisterGalaxyTexture_RenderThread(GraphBuilder, 4);   // D-259
		P->UniGalShapeTune = R.GalaxyShapeTune_RenderThread();
		P->UniGalMap = R.RegisterGalaxyMap_RenderThread(GraphBuilder);   // D-214: galaxies place from their maps
	}

	/** D-214: the split place pass (EVAL, SCAN, WRITE) over NumTasks tasks whose plans are in
	 *  PlanBuf (chunk base, chunks, planned candidates) and PlanTotalBuf ([0] chunks in use), on a
	 *  grid of MaxChunks groups (padding groups idle). AllocBuf: the one-trip ranges (null: the
	 *  tasks' own). Writes the pool and AccBuf. */
	void UniAddSplitPlace(FRDGBuilder& GraphBuilder, uint32 NumTasks, uint32 MaxChunks, FRDGBufferRef TaskBuf, FRDGBufferRef CountBuf,
		FRDGBufferRef PlanBuf, FRDGBufferRef PlanTotalBuf, FRDGBufferRef AllocBuf, FRDGBufferRef AccBuf, const TCHAR* Suffix)
	{
		FUniRenderer& R = FUniRenderer::Get();
		const bool bAlloc = AllocBuf != nullptr;
		if (!bAlloc) { AllocBuf = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(FUintVector4), 1), TEXT("UniGenAllocNone")); AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(AllocBuf), 0u); }
		const uint32 Chunks = FMath::Max(MaxChunks, 1u);
		FRDGBufferRef MaskBuf = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), Chunks * 8u), TEXT("UniGenChunkMask"));
		FRDGBufferRef ChunkCountBuf = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), Chunks), TEXT("UniGenChunkCount"));
		FRDGBufferRef PrefixBuf = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), Chunks), TEXT("UniGenChunkPrefix"));
		uint32 GroupsX = 1;
		const FIntVector Groups = WrappedGroups(Chunks, GroupsX);
		{
			FUniGenEvalCS::FParameters* P = GraphBuilder.AllocParameters<FUniGenEvalCS::FParameters>();
			P->InTasks = GraphBuilder.CreateSRV(TaskBuf);
			P->InCounts = GraphBuilder.CreateSRV(CountBuf);
			P->InPlan = GraphBuilder.CreateSRV(PlanBuf);
			P->InPlanTotal = GraphBuilder.CreateSRV(PlanTotalBuf);
			P->InAlloc = GraphBuilder.CreateSRV(AllocBuf);
			P->OutChunkMask = GraphBuilder.CreateUAV(MaskBuf);
			P->OutChunkCount = GraphBuilder.CreateUAV(ChunkCountBuf);
			P->UseAlloc = bAlloc ? 1u : 0u;
			P->NumTasks = NumTasks;
			P->DispatchGroupsX = GroupsX;
			UniFillGenTextures(GraphBuilder, P);
			TShaderMapRef<FUniGenEvalCS> CS(GetGlobalShaderMap(GMaxRHIFeatureLevel));
			FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("Uni.Gen.Eval %u tasks, %u chunks%s", NumTasks, MaxChunks, Suffix), CS, P, Groups);
		}
		{
			FUniGenScanCS::FParameters* P = GraphBuilder.AllocParameters<FUniGenScanCS::FParameters>();
			P->InPlan = GraphBuilder.CreateSRV(PlanBuf);
			P->InChunkCount = GraphBuilder.CreateSRV(ChunkCountBuf);
			P->OutChunkPrefix = GraphBuilder.CreateUAV(PrefixBuf);
			P->OutAccepted = GraphBuilder.CreateUAV(AccBuf);
			P->NumTasks = NumTasks;
			TShaderMapRef<FUniGenScanCS> CS(GetGlobalShaderMap(GMaxRHIFeatureLevel));
			FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("Uni.Gen.Scan %u tasks%s", NumTasks, Suffix), CS, P, FIntVector(FMath::DivideAndRoundUp(int32(NumTasks), 64), 1, 1));
		}
		{
			FUniGenWriteCS::FParameters* P = GraphBuilder.AllocParameters<FUniGenWriteCS::FParameters>();
			P->InTasks = GraphBuilder.CreateSRV(TaskBuf);
			P->InCounts = GraphBuilder.CreateSRV(CountBuf);
			P->InPlan = GraphBuilder.CreateSRV(PlanBuf);
			P->InPlanTotal = GraphBuilder.CreateSRV(PlanTotalBuf);
			P->InAlloc = GraphBuilder.CreateSRV(AllocBuf);
			P->InSlices = GraphBuilder.CreateSRV(R.RegisterSlices_RenderThread(GraphBuilder));
			P->InLut = GraphBuilder.CreateSRV(R.RegisterLut_RenderThread(GraphBuilder));
			P->InChunkMask = GraphBuilder.CreateSRV(MaskBuf);
			P->InChunkCount = GraphBuilder.CreateSRV(ChunkCountBuf);
			P->InChunkPrefix = GraphBuilder.CreateSRV(PrefixBuf);
			P->OutPool = GraphBuilder.CreateUAV(R.RegisterPool_RenderThread(GraphBuilder));
			P->OutAccepted = GraphBuilder.CreateUAV(AccBuf);
			P->UseAlloc = bAlloc ? 1u : 0u;
			P->NumTasks = NumTasks;
			P->DispatchGroupsX = GroupsX;
			UniFillGenTextures(GraphBuilder, P);
			TShaderMapRef<FUniGenWriteCS> CS(GetGlobalShaderMap(GMaxRHIFeatureLevel));
			FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("Uni.Gen.Write %u tasks%s", NumTasks, Suffix), CS, P, Groups);
		}
	}
}

void FUniGpuGenBackend::SubmitProbe(std::shared_ptr<UniCore::FGenBatch> Batch)
{
	check(IsInGameThread());
	TRACE_CPUPROFILER_EVENT_SCOPE(Uni_GenSubmitProbe);
	TSharedPtr<FRequest, ESPMode::ThreadSafe> Req = MakeShared<FRequest, ESPMode::ThreadSafe>();
	Req->Batch = Batch;
	Req->Probe.StartTime = FPlatformTime::Seconds();
	if (!UniShadersEnabled())
	{
		// uu.Shaders=0: nothing to dispatch. The batch fails closed on its first poll.
		Batch->bFailed = true;
		Req->Probe.bCopied = true;
		Requests.Add(Batch->Ticket, Req);
		return;
	}
	// Allocated HERE, on the calling thread, not in the render command (lesson #24).
	Req->CountReadback = MakeUnique<FRHIGPUBufferReadback>(TEXT("UniGenCountReadback"));
	Requests.Add(Batch->Ticket, Req);

	TArray<UniCore::FGenTaskGPU> Tasks;
	Tasks.Append(Batch->Tasks.data(), int32(Batch->Tasks.size()));
	TSharedRef<TArray<UniCore::FGenTaskGPU>, ESPMode::ThreadSafe> Payload = MakeShared<TArray<UniCore::FGenTaskGPU>, ESPMode::ThreadSafe>(MoveTemp(Tasks));
	ENQUEUE_RENDER_COMMAND(UniGenProbe)([Req, Payload](FRHICommandListImmediate& RHICmdList)
	{
		Req->Probe.StartTime = FPlatformTime::Seconds();   // the timeout runs from execution, not from enqueue
		TRACE_CPUPROFILER_EVENT_SCOPE(Uni_GenProbe_RT);
		const uint32 NumTasks = uint32(Payload->Num());
		if (NumTasks == 0) { Req->Probe.bSubmitted = true; return; }
		FRDGBuilder GraphBuilder(RHICmdList);
		{
			RDG_EVENT_SCOPE(GraphBuilder, "Uni.Gen.Probe %u tasks", NumTasks);   // D-215
			FRDGBufferRef TaskBuf = UploadStructured(GraphBuilder, TEXT("UniGenTasks"), *Payload);
			FRDGBufferDesc CountDesc = FRDGBufferDesc::CreateStructuredDesc(UniGpuLayout::TaskCountBytes, NumTasks);
			CountDesc.Usage |= EBufferUsageFlags::SourceCopy;
			FRDGBufferRef CountBuf = GraphBuilder.CreateBuffer(CountDesc, TEXT("UniGenCounts"));
			FUniGenProbeCS::FParameters* P = GraphBuilder.AllocParameters<FUniGenProbeCS::FParameters>();
			P->InTasks = GraphBuilder.CreateSRV(TaskBuf);
			P->OutCounts = GraphBuilder.CreateUAV(CountBuf);
			P->NumTasks = NumTasks;
			UniFillGenTextures(GraphBuilder, P);
			uint32 GroupsX = 1;
			const FIntVector Groups = WrappedGroups(NumTasks, GroupsX);
			P->DispatchGroupsX = GroupsX;
			TShaderMapRef<FUniGenProbeCS> CS(GetGlobalShaderMap(GMaxRHIFeatureLevel));
			FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("Uni.Gen.Probe %u tasks", NumTasks), CS, P, Groups);
			AddEnqueueCopyPass(GraphBuilder, Req->CountReadback.Get(), CountBuf, NumTasks * UniGpuLayout::TaskCountBytes);
		}   // D-215: the scope closes before Execute (RDG: no open scope at Execute)
		GraphBuilder.Execute();
		Req->Probe.bSubmitted = true;
	});
}

void FUniGpuGenBackend::SubmitPlace(std::shared_ptr<UniCore::FGenBatch> Batch)
{
	check(IsInGameThread());
	TRACE_CPUPROFILER_EVENT_SCOPE(Uni_GenSubmitPlace);
	TSharedPtr<FRequest, ESPMode::ThreadSafe>* Found = Requests.Find(Batch->Ticket);
	if (!Found) { return; }
	TSharedPtr<FRequest, ESPMode::ThreadSafe> Req = *Found;
	Req->Place.StartTime = FPlatformTime::Seconds();
	Req->AcceptedReadback = MakeUnique<FRHIGPUBufferReadback>(TEXT("UniGenAcceptedReadback"));
	Req->ObjectReadback = MakeUnique<FRHIGPUBufferReadback>(TEXT("UniGenObjectReadback"));

	struct FPlacePayload
	{
		TArray<UniCore::FGenTaskGPU> Tasks;
		TArray<UniCore::FTaskCountGPU> Counts;
		TArray<FUintVector4> Plan;    // D-214: (chunk base, chunks, planned candidates, 0) per task
		uint32 TotalChunks = 0;
		TArray<TPair<uint32, uint32>> Ranges;
		TArray<uint32> WriteIndex;
		TArray<UniCore::FObjectGPU> WriteRecord;
	};
	TSharedRef<FPlacePayload, ESPMode::ThreadSafe> Payload = MakeShared<FPlacePayload, ESPMode::ThreadSafe>();
	Payload->Tasks.Append(Batch->Tasks.data(), int32(Batch->Tasks.size()));
	Payload->Counts.Append(Batch->Counts.data(), int32(Batch->Counts.size()));
	// D-214: the split place pass's plans (the CPU knows the capacities here).
	for (int32 I = 0; I < Payload->Tasks.Num(); ++I)
	{
		const uint32 Pl = I < Payload->Counts.Num() ? UniCore::PlanCandidatesOf(Payload->Tasks[I].PoolCapacity, Payload->Counts[I]) : 0u;
		const uint32 Ch = UniHlsl::Uni_PlanChunks(Pl);
		Payload->Plan.Add(FUintVector4(Payload->TotalChunks, Ch, Pl, 0u));
		Payload->TotalChunks += Ch;
	}
	for (const auto& R : Batch->ReadRanges) { Payload->Ranges.Add(TPair<uint32, uint32>(R.first, R.second)); }
	for (const auto& W : Batch->Writes) { Payload->WriteIndex.Add(W.first); Payload->WriteRecord.Add(W.second); }

	ENQUEUE_RENDER_COMMAND(UniGenPlace)([Req, Payload](FRHICommandListImmediate& RHICmdList)
	{
		Req->Place.StartTime = FPlatformTime::Seconds();
		TRACE_CPUPROFILER_EVENT_SCOPE(Uni_GenPlace_RT);
		const uint32 NumTasks = uint32(Payload->Tasks.Num());
		FRDGBuilder GraphBuilder(RHICmdList);
		{
			RDG_EVENT_SCOPE(GraphBuilder, "Uni.Gen.Place %u tasks", NumTasks);   // D-215
			FUniRenderer& R = FUniRenderer::Get();
			FRDGBufferRef PoolBuf = R.RegisterPool_RenderThread(GraphBuilder);
			FRDGBufferRef SliceBuf = R.RegisterSlices_RenderThread(GraphBuilder);
			FRDGBufferRef LutBuf = R.RegisterLut_RenderThread(GraphBuilder);
			FRDGBufferDesc AccDesc = FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), FMath::Max(NumTasks, 1u));
			AccDesc.Usage |= EBufferUsageFlags::SourceCopy;
			FRDGBufferRef AccBuf = GraphBuilder.CreateBuffer(AccDesc, TEXT("UniGenAccepted"));
			if (NumTasks > 0)
			{
				// D-214: the split place pass (EVAL, SCAN, WRITE), plans from the CPU.
				(void)SliceBuf; (void)LutBuf;
				TArray<uint32> Total; Total.Add(Payload->TotalChunks);
				UniAddSplitPlace(GraphBuilder, NumTasks, Payload->TotalChunks,
					UploadStructured(GraphBuilder, TEXT("UniGenTasks"), Payload->Tasks),
					UploadStructured(GraphBuilder, TEXT("UniGenCountsIn"), Payload->Counts),
					UploadStructured(GraphBuilder, TEXT("UniGenPlan"), Payload->Plan),
					UploadStructured(GraphBuilder, TEXT("UniGenPlanTotal"), Total),
					nullptr, AccBuf, TEXT(""));
			}
			else
			{
				AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(AccBuf), 0u);
			}
			if (Payload->WriteIndex.Num() > 0)
			{
				FUniScatterCS::FParameters* P = GraphBuilder.AllocParameters<FUniScatterCS::FParameters>();
				P->InScatterIndex = GraphBuilder.CreateSRV(UploadStructured(GraphBuilder, TEXT("UniScatterIndex"), Payload->WriteIndex));
				P->InScatterRecord = GraphBuilder.CreateSRV(UploadStructured(GraphBuilder, TEXT("UniScatterRecord"), Payload->WriteRecord));
				P->OutPool = GraphBuilder.CreateUAV(PoolBuf);
				P->NumWrites = uint32(Payload->WriteIndex.Num());
				TShaderMapRef<FUniScatterCS> CS(GetGlobalShaderMap(GMaxRHIFeatureLevel));
				FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("Uni.Gen.ScatterAnchors"), CS, P, FIntVector(FMath::DivideAndRoundUp(Payload->WriteIndex.Num(), 64), 1, 1));
			}
			// Emitter objects back to the CPU (contributors): copy the ranges into one staging buffer.
			uint32 TotalObjects = 0;
			for (const TPair<uint32, uint32>& Rg : Payload->Ranges) { TotalObjects += Rg.Value; }
			FRDGBufferDesc StageDesc = FRDGBufferDesc::CreateStructuredDesc(UniGpuLayout::ObjectBytes, FMath::Max(TotalObjects, 1u));
			StageDesc.Usage |= EBufferUsageFlags::SourceCopy;
			FRDGBufferRef Stage = GraphBuilder.CreateBuffer(StageDesc, TEXT("UniGenReadObjects"));
			uint64 Dst = 0;
			for (const TPair<uint32, uint32>& Rg : Payload->Ranges)
			{
				AddCopyBufferPass(GraphBuilder, Stage, Dst, PoolBuf, uint64(Rg.Key) * UniGpuLayout::ObjectBytes, uint64(Rg.Value) * UniGpuLayout::ObjectBytes);
				Dst += uint64(Rg.Value) * UniGpuLayout::ObjectBytes;
			}
			if (TotalObjects == 0) { AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Stage), 0u); }
			AddEnqueueCopyPass(GraphBuilder, Req->AcceptedReadback.Get(), AccBuf, FMath::Max(NumTasks, 1u) * sizeof(uint32));
			AddEnqueueCopyPass(GraphBuilder, Req->ObjectReadback.Get(), Stage, FMath::Max(TotalObjects, 1u) * UniGpuLayout::ObjectBytes);
		}   // D-215: the scope closes before Execute (RDG: no open scope at Execute)
		GraphBuilder.Execute();
		Req->Place.bSubmitted = true;
	});
}

void FUniGpuGenBackend::SubmitFused(std::shared_ptr<UniCore::FGenBatch> Batch)
{
	check(IsInGameThread());
	TRACE_CPUPROFILER_EVENT_SCOPE(Uni_GenSubmitFused);
	TSharedPtr<FRequest, ESPMode::ThreadSafe> Req = MakeShared<FRequest, ESPMode::ThreadSafe>();
	Req->Batch = Batch;
	Req->bFused = true;
	Req->Probe.bCopied = true;   // one phase: Place tracks the whole trip
	Req->Place.StartTime = FPlatformTime::Seconds();
	if (!UniShadersEnabled())
	{
		Batch->bFailed = true;
		Req->Place.bCopied = true;
		Requests.Add(Batch->Ticket, Req);
		return;
	}
	// Allocated HERE, on the calling thread, not in the render command (lesson #24).
	Req->CountReadback = MakeUnique<FRHIGPUBufferReadback>(TEXT("UniGenCountReadback"));
	Req->AcceptedReadback = MakeUnique<FRHIGPUBufferReadback>(TEXT("UniGenAcceptedReadback"));
	Requests.Add(Batch->Ticket, Req);

	struct FFusedPayload
	{
		TArray<UniCore::FGenTaskGPU> Tasks;
		uint32 ArenaBase = 0, ArenaCap = 0, MaxPerCell = 0;
		uint32 CandidateCap = 0, ChunkCap = 1;   // D-214
	};
	TSharedRef<FFusedPayload, ESPMode::ThreadSafe> Payload = MakeShared<FFusedPayload, ESPMode::ThreadSafe>();
	Payload->Tasks.Append(Batch->Tasks.data(), int32(Batch->Tasks.size()));
	Payload->ArenaBase = Batch->ArenaBase;
	Payload->ArenaCap = Batch->ArenaCap;
	Payload->MaxPerCell = Batch->MaxPerCell;
	Payload->CandidateCap = uint32(FMath::Min<uint64>(Batch->CandidateCap, 0xFFFFFFFFull));
	Payload->ChunkCap = FMath::Clamp<uint32>(Batch->ChunkCap, 1u, 1u << 20);

	ENQUEUE_RENDER_COMMAND(UniGenFused)([Req, Payload](FRHICommandListImmediate& RHICmdList)
	{
		Req->Place.StartTime = FPlatformTime::Seconds();   // the timeout runs from execution, not from enqueue
		TRACE_CPUPROFILER_EVENT_SCOPE(Uni_GenFused_RT);
		const uint32 NumTasks = uint32(Payload->Tasks.Num());
		if (NumTasks == 0) { Req->Place.bSubmitted = true; return; }
		FRDGBuilder GraphBuilder(RHICmdList);
		{
			RDG_EVENT_SCOPE(GraphBuilder, "Uni.Gen.OneTrip %u tasks", NumTasks);   // D-215: a named scope, so traces and ProfileGPU show generation (pass names alone do not)
			FUniRenderer& R = FUniRenderer::Get();
			FRDGBufferRef TaskBuf = UploadStructured(GraphBuilder, TEXT("UniGenTasks"), Payload->Tasks);
			FRDGBufferDesc CountDesc = FRDGBufferDesc::CreateStructuredDesc(UniGpuLayout::TaskCountBytes, NumTasks);
			CountDesc.Usage |= EBufferUsageFlags::SourceCopy;
			FRDGBufferRef CountBuf = GraphBuilder.CreateBuffer(CountDesc, TEXT("UniGenCounts"));
			FRDGBufferRef AllocBuf = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(FUintVector4), NumTasks), TEXT("UniGenAlloc"));
			FRDGBufferRef PlanBuf = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(FUintVector4), NumTasks), TEXT("UniGenPlan"));   // D-214
			FRDGBufferRef PlanTotalBuf = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), 1), TEXT("UniGenPlanTotal"));
			FRDGBufferDesc AccDesc = FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), NumTasks);
			AccDesc.Usage |= EBufferUsageFlags::SourceCopy;
			FRDGBufferRef AccBuf = GraphBuilder.CreateBuffer(AccDesc, TEXT("UniGenAccepted"));
			uint32 GroupsX = 1;
			const FIntVector Groups = WrappedGroups(NumTasks, GroupsX);
			{
				FUniGenProbeCS::FParameters* P = GraphBuilder.AllocParameters<FUniGenProbeCS::FParameters>();
				P->InTasks = GraphBuilder.CreateSRV(TaskBuf);
				P->OutCounts = GraphBuilder.CreateUAV(CountBuf);
				P->NumTasks = NumTasks;
				P->DispatchGroupsX = GroupsX;
				UniFillGenTextures(GraphBuilder, P);
				TShaderMapRef<FUniGenProbeCS> CS(GetGlobalShaderMap(GMaxRHIFeatureLevel));
				FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("Uni.Gen.Probe %u tasks (one trip)", NumTasks), CS, P, Groups);
			}
			{
				FUniGenAllocCS::FParameters* P = GraphBuilder.AllocParameters<FUniGenAllocCS::FParameters>();
				P->InTasks = GraphBuilder.CreateSRV(TaskBuf);
				P->InCounts = GraphBuilder.CreateSRV(CountBuf);
				P->OutAlloc = GraphBuilder.CreateUAV(AllocBuf);
				P->OutPlan = GraphBuilder.CreateUAV(PlanBuf);
				P->OutPlanTotal = GraphBuilder.CreateUAV(PlanTotalBuf);
				P->NumTasks = NumTasks;
				P->DispatchGroupsX = 1u;
				P->ArenaBase = Payload->ArenaBase;
				P->ArenaCap = Payload->ArenaCap;
				P->MaxPerCell = Payload->MaxPerCell;
				P->CandidateCap = Payload->CandidateCap;
				P->ChunkCap = Payload->ChunkCap;
				TShaderMapRef<FUniGenAllocCS> CS(GetGlobalShaderMap(GMaxRHIFeatureLevel));
				FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("Uni.Gen.Alloc %u tasks", NumTasks), CS, P, FIntVector(1, 1, 1));
			}
			// D-214: the split place pass over the chunks ALLOC planned (a fixed grid of ChunkCap groups).
			UniAddSplitPlace(GraphBuilder, NumTasks, Payload->ChunkCap, TaskBuf, CountBuf, PlanBuf, PlanTotalBuf, AllocBuf, AccBuf, TEXT(" (one trip)"));
			AddEnqueueCopyPass(GraphBuilder, Req->CountReadback.Get(), CountBuf, NumTasks * UniGpuLayout::TaskCountBytes);
			AddEnqueueCopyPass(GraphBuilder, Req->AcceptedReadback.Get(), AccBuf, NumTasks * sizeof(uint32));
		}   // D-215: the scope closes before Execute (RDG: no open scope at Execute)
		GraphBuilder.Execute();
		Req->Place.bSubmitted = true;
	});
}

bool FUniGpuGenBackend::PollFused(const UniCore::FGenBatch& Batch)
{
	return Poll(Batch, true);
}

bool FUniGpuGenBackend::Poll(const UniCore::FGenBatch& Batch, bool bPlace)
{
	check(IsInGameThread());
	TSharedPtr<FRequest, ESPMode::ThreadSafe>* Found = Requests.Find(Batch.Ticket);
	if (!Found) { return true; }
	TSharedPtr<FRequest, ESPMode::ThreadSafe> Req = *Found;
	FRequest::FPhase& Ph = bPlace ? Req->Place : Req->Probe;
	if (Ph.bCopied)
	{
		if (bPlace || Req->Batch->bFailed)
		{
			Requests.Remove(Batch.Ticket);
			if (!Req->Batch->bFailed) { FUniRenderer::Get().Stats.GenBatchesCompleted++; }
		}
		return true;
	}
	// Fail closed on timeout (lessons #1, #24, #27): the batch is marked failed and its cells are
	// not drawn; never a CPU substitute. The clock starts when the render thread executes the
	// command, so render-thread latency does not count, with a long cap before that.
	const double Now = FPlatformTime::Seconds();
	const double Limit = Ph.bSubmitted ? UniGpuLayout::ReadbackTimeoutSeconds : 5.0 * UniGpuLayout::ReadbackTimeoutSeconds;
	if (Now - Ph.StartTime.load() > Limit && !Ph.bCopyEnqueued)
	{
		UE_LOG(LogUniRender, Warning, TEXT("UnifiedUniverse: generation batch %llu timed out in the %s phase; its cells fail closed."), Batch.Ticket, bPlace ? TEXT("place") : TEXT("probe"));
		Req->Batch->bFailed = true;
		Ph.bCopied = true;
		FUniRenderer::Get().Stats.GenBatchesFailed++;
		return Poll(Batch, bPlace);
	}
	if (!Ph.bSubmitted || Ph.bCopyEnqueued) { return false; }
	if (!bPlace && Req->Batch->Tasks.empty()) { Req->Batch->Counts.clear(); Ph.bCopied = true; return true; }
	FRHIGPUBufferReadback* RbA = bPlace ? Req->AcceptedReadback.Get() : Req->CountReadback.Get();
	FRHIGPUBufferReadback* RbB = bPlace ? (Req->bFused ? Req->CountReadback.Get() : Req->ObjectReadback.Get()) : nullptr;   // D-207: a one trip brings its counts back with it
	if (!RbA->IsReady() || (RbB && !RbB->IsReady())) { return false; }
	// Lock() is render-thread only (lesson #24): marshal the copy there.
	Ph.bCopyEnqueued = true;
	ENQUEUE_RENDER_COMMAND(UniGenCopy)([Req, bPlace](FRHICommandListImmediate&)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(Uni_GenCopy_RT);
		std::shared_ptr<UniCore::FGenBatch> B = Req->Batch;
		const size_t N = B->Tasks.size();
		if (!bPlace)
		{
			B->Counts.resize(N);
			if (N)
			{
				const void* Src = Req->CountReadback->Lock(uint32(N * sizeof(UniCore::FTaskCountGPU)));
				FMemory::Memcpy(B->Counts.data(), Src, N * sizeof(UniCore::FTaskCountGPU));
				Req->CountReadback->Unlock();
			}
			Req->Probe.bCopied = true;
		}
		else
		{
			B->Accepted.resize(N);
			if (N)
			{
				const void* Src = Req->AcceptedReadback->Lock(uint32(N * sizeof(uint32)));
				FMemory::Memcpy(B->Accepted.data(), Src, N * sizeof(uint32));
				Req->AcceptedReadback->Unlock();
			}
			if (Req->bFused)
			{
				// D-207: the counts (the streamer recomputes the ranges from them, FuseAllocate).
				B->Counts.resize(N);
				if (N)
				{
					const void* Src = Req->CountReadback->Lock(uint32(N * sizeof(UniCore::FTaskCountGPU)));
					FMemory::Memcpy(B->Counts.data(), Src, N * sizeof(UniCore::FTaskCountGPU));
					Req->CountReadback->Unlock();
				}
				Req->Place.bCopied = true;
				return;
			}
			size_t Total = 0;
			for (const auto& R : B->ReadRanges) { Total += R.second; }
			B->ReadObjects.resize(Total);
			if (Total)
			{
				const void* Src = Req->ObjectReadback->Lock(uint32(Total * sizeof(UniCore::FObjectGPU)));
				FMemory::Memcpy(B->ReadObjects.data(), Src, Total * sizeof(UniCore::FObjectGPU));
				Req->ObjectReadback->Unlock();
			}
			Req->Place.bCopied = true;
		}
	});
	return false;
}

bool FUniGpuGenBackend::PollProbe(const UniCore::FGenBatch& Batch)
{
	const bool bDone = Poll(Batch, false);
	return bDone;
}

bool FUniGpuGenBackend::PollPlace(const UniCore::FGenBatch& Batch)
{
	return Poll(Batch, true);
}
