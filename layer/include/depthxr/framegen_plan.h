#pragma once

#include <array>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "depthxr/image_postfx.h"
#include "depthxr/settings.h"

namespace depthxr {

// API-neutral description of one Frame Generation GPU submission. The plan is
// computed once on the CPU and replayed by the Direct3D 11, Direct3D 12 and
// Vulkan backends, so the algorithm (pass order, pyramid sizes and shader
// constants) has exactly one implementation.

enum class FrameGenPass : std::uint8_t {
    kLuma,
    kDownsample,
    kSearch,
    kRefine,
    kFilter,
    kSynthesizeUnorm8,
    kSynthesizeFloat16,
    kDepth,      // the application's depth image to linear view depth (capture time)
    kDepthCheck, // scores readings of the depth against the other eye
    kDepthTrust, // per texel, drops depth the other eye disproves
    // Optical flow hardware (FrameGenTuning::hardware_flow): the half-
    // resolution luma pair to 8-bit images for it; the backend runs it right
    // after this dispatch.
    kFlowPack,
    kFlowUnpack, // its vectors into the flow field, with our match cost
    // Depth (Direct3D 12): each texel's trust score from the other eye's
    // evidence (kDepthTrust), the previous frame and last frame's score;
    // drops depth the score disproves.
    kTrustUpdate,
    // The eye-shift map (FrameGenViewRequest::shift): where each texel of the
    // newest frame lands seen from the eye's position at a generated frame's
    // time; nearest content wins, uncovered texels stretch the background.
    kShiftClear,
    kShiftSplat,
    kShiftResolve,
    kShiftFill,
    // Optical flow hardware matching frames as rendered, started when the
    // game releases each image: its half-resolution luma (no head movement
    // taken out), recorded with the capture (FrameGenViewRequest::hardware_raw).
    kFlowPackRaw,
    // Depth (Direct3D 12): drops the depth of regions the trust scores
    // disprove (kTrustUpdate scores, this decides), every texel it can
    // without its neighbours; kTrustSurface the rest.
    kTrustResolve,
    // Direct3D 12: the shading-rate image of the synthesis draw (coarse
    // shading off the view axis where no cockpit content is), recorded by
    // the backend itself.
    kShadingRate,
    // World motion (FrameGenViewRequest::world_motion): one iteration of a
    // robust fit of the world's rotation and translation to the measured
    // flow of world content, summed per group, then solved.
    kWorldReduce,
    kWorldSolve,
    // Depth (Direct3D 12): the trust scores (counted per tile by
    // kTrustUpdate) summed over the tiles around each, for kTrustResolve to
    // judge texels without evidence of their own by the surface around them.
    kTrustVote,
    // Depth (Direct3D 12): per tile, how well the other eye lines up at
    // scales of the depth (recorded with kDepthTrust), then the scale each
    // surface lines up best at, which kTrustResolve applies.
    kDepthScale,
    kDepthScaleVote,
    // Depth (Direct3D 12): for a frame moved by the previous real frame's
    // motion (FrameGenSynthesisPlan's stale flow), the previous frame's
    // resolved depth on this frame's grid, for its eye-shift map.
    kDepthStale,
    // Depth (Direct3D 12) for a game that fills only one eye's
    // (FrameGenDepthEyes): the other eye's linear depth moved to the empty
    // eye's view, nearest content winning (options.x 0 clears the keys, 1
    // splats), then resolved into the empty eye's linear depth.
    kDepthCrossSplat,
    kDepthCrossResolve,
    // Engine motion vectors, stage 0 (Direct3D 12, FrameGenGpu::CaptureMotion):
    // a game's motion vector images fingerprinted and sampled on its own
    // queue (FrameGenEngineCensus), whether or not it ever acquires them.
    // Nothing generated frames are made from reads what it writes.
    kEngineCensus,
    // Engine motion vectors, stage 2 (Direct3D 12, FrameGenGpu::CaptureMotion):
    // the vectors of the image a frame's are in, as rendered, resampled to
    // each eye's half-resolution grid (kEngineRaw) on the game's queue, both
    // eyes in one dispatch (BuildFrameGenMotionCaptureDispatch).
    kEngineCapture,
    // Engine motion vectors, stage 3 (FrameGenViewRequest::engine_motion):
    // the evidence on a frame's vectors (against the poses, the frame's luma
    // and its measured flow) summed per group of a grid of samples, then
    // solved into the frame's verdict (see AppendEngineEvidence). Nothing
    // generated frames are made from reads what they write.
    kEngineReduce,
    kEngineSolve,
    // Engine motion vectors, stage 4 (FrameGenTuning::world_delta): the
    // world's motion worked out on the CPU from the game's appSpaceDeltaPose
    // (FrameGenEngineWorldParams), written into kWorldParams in place of the
    // fit (kWorldReduce, kWorldSolve) by one thread.
    kWorldSet,
    // Engine motion vectors, stage 5 (FrameGenTuning::engine_mode kAssist,
    // AppendEngineAssist): each flow cell's candidates from the frame's raw
    // vectors (its nearest and farthest surface's, as Frame Generation's flow),
    // then the measured flow or the vectors per cell, whichever the luma
    // follows better (kEngineFlow, the flow the filters read, and the cells'
    // labels), then each tile's trust in the vectors from the labels.
    kEngineConvert,
    kEngineMerge,
    kEngineTiles,
    // Engine motion vectors, stage 7 (FrameGenTuning::engine_map): the
    // engine motion map, built as kShiftSplat, kShiftResolve and kShiftFill
    // build the motion map, each texel moved by its flow cell's label (passes
    // of their own: the eye-shift map's stay as they were).
    kShiftSplatEngine,
    kShiftResolveEngine,
    kShiftFillEngine,
    // Depth (Direct3D 12): after kTrustResolve, the disproved texels it left
    // open dropped or kept by the surface around them as it decided that
    // (kDepthDecided), so no texel reads a neighbour another is writing.
    kTrustSurface,
    // Research (FrameGenTuning::flow_prior): kFilter with the flow prior
    // (kFrameGenFlagFlowPrior) built in; kFilter itself stays without it.
    kFilterPrior,
    // Research (FrameGenTuning::sharpen): kSynthesizeUnorm8 and
    // kSynthesizeFloat16 with the Interpolate blend's sharpening
    // (kFrameGenSharpenShift) built in; the plain passes stay without it.
    kSynthesizeUnorm8Sharpen,
    kSynthesizeFloat16Sharpen,
    // Research (FrameGenTuning::prop_hold): the synthesis passes with the
    // prop hold (kFrameGenFlagPropHold) built in, then with the sharpening
    // too; the plain and sharpened passes stay without it.
    kSynthesizeUnorm8Prop,
    kSynthesizeFloat16Prop,
    kSynthesizeUnorm8PropSharpen,
    kSynthesizeFloat16PropSharpen,
    // Research (FrameGenViewRequest::implicit_near, Direct3D 12): the near
    // mask of a view the game gives no depth for, worked out from the images
    // alone. Stereo: the matching cost of each cell of the view's luma
    // against its stereo partner's at kFrameGenImplicitHypotheses inverse
    // depths along the pair's real geometry (kImplicitStereoCost), summed
    // over a window and the best taken with its confidence (kImplicitStereo),
    // then kept only where the partner's own estimate agrees and classed by
    // distance (kImplicitStereoCheck). Head parallax: the squared luma
    // difference of the newest frame against the previous one (head rotation
    // taken out) at inverse depths along the line the head's translation
    // moves content fixed in the application's space (kImplicitParallaxCost),
    // summed along rows (kImplicitParallaxBox). kImplicitFuse sums those down
    // columns, labels each cell near or far by parallax, fuses the two cues
    // and accumulates the result over frames into the mask (kImplicitNear).
    // The mask classifies content; no pixel is ever moved by its depths.
    kImplicitStereoCost,
    kImplicitStereo,
    kImplicitStereoCheck,
    kImplicitParallaxCost,
    kImplicitParallaxBox,
    kImplicitFuse,
    // Research (FrameGenTuning::layers, Direct3D 12): kSynthesizeUnorm8 and
    // kSynthesizeFloat16 with the two layers (kFrameGenFlagLayers) built in;
    // the plain passes stay without them, their registers and cost too.
    kSynthesizeUnorm8Layers,
    kSynthesizeFloat16Layers,
};
inline constexpr std::size_t kFrameGenPassCount = 55;

// Logical textures owned per view. History and filtered flow are ping-pong
// pairs: "newest" is written this submission, "previous" is last
// submission's. The backend flips the pair after each successful view.
enum class FrameGenTextureKind : std::uint8_t {
    kNone,
    kHistoryNewest,
    kHistoryPrevious,
    kLumaNewest,
    kLumaPrevious,
    kFlow,
    kFilteredNewest,
    kFilteredPrevious,
    kOutput,
    kDepth, // newest frame's linear view depth in meters, at half resolution
    // Optical flow hardware: its 8-bit inputs at half resolution and its
    // vectors (16-bit S10.5 pixels of the inputs, from newest to previous)
    // at kFrameGenHardwareFlowLevel.
    kHardwareNewest,
    kHardwarePrevious,
    kHardwareFlow,
    // Depth trust scores (kTrustUpdate) at half resolution, a ping-pong pair
    // like the history.
    kTrustNewest,
    kTrustPrevious,
    // The eye-shift map at half resolution: the splat keys (nearest content
    // reaching each texel) and the offsets back to the newest frame.
    kShiftKeys,
    kShiftMap,
    // The previous frame's linear depth (kDepth one submission on), for
    // content it did not see (FrameGenViewRequest::depth_previous).
    kDepthPrevious,
    // World motion: the per-group sums of kWorldReduce (8 RGBA32F texels per
    // group in one row) and the fit (6 RGBA32F texels: rotation and 1 when
    // valid; translation and the inlier share; then, from kWorldSet, the
    // translation's scale, 1 (the application's movement: 0 for the fit), the
    // rotation's sign and 0; the rotation as a quaternion; and the fit's
    // first two texels again, which kWorldSet leaves: the watchdog's
    // readback, FrameGenTuning::delta_watchdog).
    kWorldPartials,
    kWorldParams,
    // Just-in-time interpolation (FrameGenTuning::cover): the newest frame's
    // flow filtered for extrapolation as well, for cover frames shown when
    // the next real frame is late. Kept per real frame like the history.
    kFilteredCover,
    // Depth trust per tile of kFrameGenTrustTile half-resolution texels:
    // disproved and confirmed counts with their mean inverse depths
    // (kTrustUpdate's second output), and the same summed over the tiles
    // around (kTrustVotes).
    kTrustTiles,
    kTrustVotes,
    // The stereo depth-scale probe per trust tile (kDepthScale, three texels
    // per tile side by side) and the vote on it (kDepthScaleVote).
    kDepthScales,
    kDepthScaleVotes,
    kDepthScaleRaw, // kDepthScaleVote's first stage, before the neighbours agree
    // kDepthStale's output: the previous frame's resolved depth read where
    // each half-resolution texel's content was in that frame.
    kDepthStale,
    // FrameGenTuning::depth_splat: the motion map at half resolution, built
    // like the eye-shift map (into kShiftKeys, once that map is built) for
    // each generated frame: offsets back to the newest frame.
    kMotionMap,
    // Engine motion vectors (kEngineCapture): the game's raw vectors at half
    // resolution, the newest capture and the one before it.
    kEngineRaw,
    kEngineRawPrevious,
    // Stage 3: the census of the image each of those was resampled from
    // (kEngineCensus's output, four texels per image), the evidence passes'
    // per-group sums (kFrameGenEnginePartialTexels RGBA32F texels per group in
    // one row), the solve (kFrameGenEngineParamsTexels: the bias, the
    // verdict) and the frame's evidence summed (kFrameGenEngineEvidenceTexels).
    kEngineCensus,
    kEngineCensusPrevious,
    kEnginePartials,
    kEngineParams,
    kEngineEvidence,
    // Stage 5 (kEngineConvert, kEngineMerge, kEngineTiles), at the final flow
    // level: each cell's two candidates (the nearest surface's vector in xy,
    // the farthest's in zw) and what kEngineMerge needs to know of them (the
    // spread, flags, the tile's trust and their classes); the flow the
    // filters read (kFlow's contract: kFlow itself where the frame's verdict
    // holds the vectors back); each cell's label (kFrameGenEngineLabel*), in
    // the ring like the filtered flow (synthesis's tint reads a real frame's);
    // and per tile of kFrameGenEngineTile cells the trust in the vectors, a
    // ping-pong pair like the history.
    kEngineCandidate,
    kEngineInfo,
    kEngineFlow,
    kEngineLabels,
    kEngineTiles,
    kEngineTilesPrevious,
    // The other view's kEngineParams, for kEngineConvert: its verdict holds
    // this view's vectors back too (the eyes take them, or not, together).
    kEngineParamsOther,
    // Stage 6 (Lead): the frame's verdict for both eyes (one RGBA32F texel,
    // kEngineSolve's stage 2), whose first 8 bytes are zero exactly when
    // both eyes' vectors may be used: copied into the view's predicate. Its
    // zw: the view's bias, for kEngineConvert's seen test (stage 8, which
    // reads both from here).
    kEngineVerdict,
    // Stage 7 (FrameGenTuning::engine_map): the world's motion a real
    // frame's filters read (kWorldParams' first four texels), copied at the
    // end of its Execute into the ring like the labels, for the engine
    // motion map of the frames written from it later
    // (FrameGenViewRequest::engine_world).
    kWorldParamsNewest,
    // kTrustResolve's second output at half resolution, for kTrustSurface:
    // the depth of each texel it decided (its magnitude), negated where it
    // left the texel open.
    kDepthDecided,
    // Research (FrameGenViewRequest::implicit_near), Direct3D 12. The stereo
    // partner view's newest luma (kLumaNewest of the other eye's view of the
    // pair, this frame's); the stereo sweep's costs (an atlas of
    // kFrameGenImplicitStereoColumns x kFrameGenImplicitStereoRows tiles of
    // the level, four hypotheses a texel); the sweep's estimate per cell
    // (inverse depth, confidence, cost, visible), this view's and the
    // partner's; and the estimate checked against the partner's and classed
    // (inverse depth, kFrameGenImplicitClass*), all at
    // kFrameGenImplicitStereoLevel. The parallax sweep's costs and their row
    // sums (atlases of kFrameGenImplicitParallaxColumns x
    // kFrameGenImplicitParallaxRows tiles) at kFrameGenImplicitLevel. The
    // mask itself at that level (a word per cell, kFrameGenImplicit*), in the
    // ring like the filtered flow: this frame's, which the filter and the
    // frames written from it read, and the frame before's.
    kLumaPartner,
    kImplicitStereoCosts,
    kImplicitStereo,
    kImplicitStereoPartner,
    kImplicitStereoLabel,
    kImplicitParallaxCosts,
    kImplicitParallaxSums,
    kImplicitNear,
    kImplicitNearPrevious,
};

// The flow level the optical flow hardware fills: a 4x4 grid on the
// half-resolution luma.
inline constexpr std::uint8_t kFrameGenHardwareFlowLevel = 3;

struct FrameGenTexture {
    FrameGenTextureKind kind{FrameGenTextureKind::kNone};
    std::uint8_t level{0}; // pyramid level for luma and flow textures (1 = half resolution)
};

// Must match FrameGenConstants in shaders/framegen.hlsl (128 bytes).
struct FrameGenConstants {
    std::array<float, 4> fov_current{};
    std::array<float, 4> fov_previous{};
    std::array<float, 4> rot0{};
    std::array<float, 4> rot1{};
    std::array<float, 4> rot2{};
    std::array<std::uint32_t, 4> size{};
    std::array<std::uint32_t, 4> options{};
    std::array<float, 4> tuning{};
};
static_assert(sizeof(FrameGenConstants) == 128, "Frame Generation constants must fit Vulkan's minimum push constant size");

inline constexpr std::uint32_t kFrameGenFlagSrgbEncode = 1u;
inline constexpr std::uint32_t kFrameGenFlagExtrapolate = 2u;
inline constexpr std::uint32_t kFrameGenFlagTemporal = 4u;
inline constexpr std::uint32_t kFrameGenFlagStill = 8u;
// The newest frame's depth is bound: the previous frame is mapped into the
// newest view by the full relative head pose, not rotation alone.
inline constexpr std::uint32_t kFrameGenFlagDepth = 16u;
// Synthesis reads the eye-shift map (input 4); options.w holds the frame
// time (half float bits) the map is for.
inline constexpr std::uint32_t kFrameGenFlagShift = 32u;
// kLuma reads the previous frame's depth (input 3): content it did not see
// is marked like content outside its view.
inline constexpr std::uint32_t kFrameGenFlagDepthPrevious = 64u;
// kFilter: world content takes the fitted world motion (input 3).
inline constexpr std::uint32_t kFrameGenFlagWorld = 128u;
// Synthesis, interpolating with depth: content only one real frame sees is
// shown from that frame alone (FrameGenTuning::occlusion).
inline constexpr std::uint32_t kFrameGenFlagOcclusion = 256u;
// Synthesis, interpolating: untrusted motion fades between the two real
// frames (FrameGenTuning::cross_fade, research).
inline constexpr std::uint32_t kFrameGenFlagCrossFade = 512u;
// Synthesis, extrapolating: the previous real frame's flow, read where the
// content was in that frame (BuildFrameGenSynthesisPlan's `stale_flow`).
inline constexpr std::uint32_t kFrameGenFlagStaleFlow = 1024u;
// Synthesis with depth: candidate vectors are also chosen by where they were
// measured against the depth of what they carry (FrameGenTuning::depth_match).
inline constexpr std::uint32_t kFrameGenFlagDepthMatch = 2048u;
// The kShift* passes build the motion map (kMotionMap; tuning[1]: the
// synthesis step), and synthesis reads it (input 5): FrameGenTuning::depth_splat.
inline constexpr std::uint32_t kFrameGenFlagDepthSplat = 4096u;
// Engine motion vectors (stage 5). kFilter: cells the game's vectors moved
// follow their label's class (input 4, kEngineLabels; options.x 1: near
// content of its own motion keeps it when it matches clearly,
// FrameGenTuning::engine_cockpit), not their distance (FrameGenTuning::
// engine_filter). Synthesis with the confidence view: tinted by the labels
// (input 5; FrameGenTuning::engine_tint). Stage 7, with
// kFrameGenFlagDepthSplat: kShiftClear and the kShift*Engine passes build
// the engine motion map (FrameGenTuning::engine_map: each texel moved by its
// cell's label, input 4, and the world's motion, input 3), and synthesis
// reads the merged one (FrameGenEngineMap::kMerged: the eye's offset in it,
// no eye-shift map).
inline constexpr std::uint32_t kFrameGenFlagEngine = 8192u;
// The engine motion map's options.x (stage 7): input 3 holds the frame's
// world motion; the map is merged (the eye's offset, rot*.w as the eye-shift
// map's, added to each texel's motion).
inline constexpr std::uint32_t kFrameGenEngineMapWorld = 1u;
inline constexpr std::uint32_t kFrameGenEngineMapMerged = 2u;
// Stage 8 (research, FrameGenTuning::engine_bidir): the kShift*Engine passes
// build the forward map instead, for an interpolated frame (tuning[1]: its
// fraction times FrameGenTuning::interval_ratio, as the flow read is the pair
// before's): the previous real frame's content (input 0 its resolved depth,
// input 1 its filtered flow) moved that far along its own motion, seen in the
// newest view, the offsets leading back into the previous frame.
inline constexpr std::uint32_t kFrameGenEngineMapForward = 4u;
// A generated frame within this time (in real frame intervals) of the one
// its real frame's engine motion map was built for reads that map again,
// scaled to its own time (FrameGenTuning::engine_map_reuse).
inline constexpr float kFrameGenEngineMapReuse = 0.35f;
// FrameGenTuning::engine_reach at most.
inline constexpr float kFrameGenEngineReachMost = 2.0f;
// kFilter: the sky (FG_WORLD_SKY and beyond) turns with the world's rotation
// where the world's motion is the application's own (kWorldSet: input 3's
// texel 2 y is 1), never with a fitted one (FrameGenTuning::world_sky).
inline constexpr std::uint32_t kFrameGenFlagWorldSky = 16384u;
// Engine motion vectors (stage 8). Synthesis, interpolating with depth: at a
// motion boundary, content whose flow cell's label says the previous frame
// did not see it (kFrameGenEngineLabelUnseen; input 5, the real frame's
// labels; where the content lies on the surface its label was chosen for) is
// shown from the newest frame alone, however well the two frames agree there
// (FrameGenTuning::engine_visibility_synthesis).
inline constexpr std::uint32_t kFrameGenFlagEngineVisibility = 32768u;
// Research (stage 8). Synthesis, interpolating with depth: content being
// covered (only the previous frame shows it) is read from the previous frame
// where the forward map (input 5, kMotionMap) puts it, and at a motion
// boundary the forward map's content is taken as being covered wherever the
// chosen vector carries content the newest frame does not show moving that
// way (FrameGenTuning::engine_bidir).
inline constexpr std::uint32_t kFrameGenFlagEngineBidir = 65536u;
// Research (FrameGenTuning::resample, the head-motion shimmer design's fix
// A). Synthesis reads the newest frame's colour by Catmull-Rom, clamped to
// the four texels around the sample (no ringing), instead of one bilinear
// tap: five bilinear taps, or with kFrameGenFlagResampleWide nine (the whole
// 4x4 filter); with kFrameGenFlagResamplePrevious the previous frame's too.
// A sample on a texel's centre, or halfway between four (a coarse pixel's
// centre), keeps its one tap; still frames, CandidateError and the luma
// pyramid stay bilinear.
inline constexpr std::uint32_t kFrameGenFlagResampleCubic = 1u << 17;
inline constexpr std::uint32_t kFrameGenFlagResampleWide = 1u << 18;
inline constexpr std::uint32_t kFrameGenFlagResamplePrevious = 1u << 19;
// With kFrameGenFlagResampleCubic (FrameGenTuning::resample_near): only where
// depth is in use and the content is nearer than 4 m (the cockpit, as
// FG_RIGID_DEPTH) at the pixel or where synthesis reads the newest frame,
// depth the other eye disproved by its magnitude; bilinear elsewhere. Set
// with depth only: without it synthesis stays bilinear.
inline constexpr std::uint32_t kFrameGenFlagResampleNear = 1u << 26;
// Research (FrameGenTuning::sharpen): synthesis, interpolating with depth,
// sharpens the blend of the two real frames on near content (as
// kFrameGenFlagResampleNear's) by the amount in options[2]'s high half (half
// float bits, the low half the diagnostic view): amount x (1 - fraction) x
// the blend's photometric confidence x what bilinear taps at the two reads'
// phases blur away, blended alike (per axis f (1 - f) / 2 of the second
// difference across each read; nothing for a read on a texel's centre or
// halfway between four, so content not moved is left as it is), clamped to
// the range of the texels the reads take up. Set, synthesis runs as
// kSynthesizeUnorm8Sharpen or kSynthesizeFloat16Sharpen.
inline constexpr std::uint32_t kFrameGenSharpenShift = 16u;
// Research (FrameGenTuning::prop_hold, the GB10 sweep's stage P1: the C172's
// propeller disc). Set by the plan with depth on frames whose
// appSpaceDeltaPose left the world still (FrameGenWorldStill; never without
// one), off still images; synthesis then runs as kSynthesize*Prop or
// kSynthesize*PropSharpen. Where a generated pixel's newest depth is known
// and 4 m or more (the disc writes none: the runway's or the sky's is
// there), the chosen candidate's CandidateError (as chosen at a motion
// boundary, else the smooth field's vector scored once) is above the
// threshold, and zero motion's is within the margin of it (nothing tracks the
// pixel better than standing still), the pixel is the newest frame's read
// there, unblended: no previous-frame blend, Occlusion() pick of the newest
// frame, cross-fade or sharpening. Never where Occlusion() found the pixel
// being covered (the previous frame alone shows it) or the depth splat has
// something nearer cover it. The threshold and margin sit in options[2]'s
// bits 4-9 and 10-15 in steps of kFrameGenPropStep (the diagnostic view keeps
// bits 0-3).
inline constexpr std::uint32_t kFrameGenFlagPropHold = 1u << 20;
inline constexpr std::uint32_t kFrameGenPropThresholdShift = 4u;
inline constexpr std::uint32_t kFrameGenPropMarginShift = 10u;
inline constexpr float kFrameGenPropStep = 0.005f;
// Research (FrameGenTuning::shift_smooth, fix B1). Synthesis with depth reads
// the eye-shift map between its texels: the four around the pixel that lie
// on the surface of the texel under it, blended bilinearly, instead of that
// texel alone (offsets in steps of two pixels).
inline constexpr std::uint32_t kFrameGenFlagShiftSmooth = 1u << 21;
// Research (FrameGenTuning::flow_prior, the head-motion shimmer diagnosis's
// hypothesis E). kFilter keeps content with nothing to track on its
// predicted motion (no residual flow, or the world's) unless its match beats
// no motion clearly (tuning y-w: by a share of its cost, a margin and a
// margin per pixel the vector lies off the prediction): with depth, the sky,
// content without depth and content the other eye put far, and with
// kFrameGenFlagFlowPriorFar all world content without a world motion;
// without depth, every cell. Bit 20 is kept for the matched sharpness
// research of the head-motion shimmer design.
inline constexpr std::uint32_t kFrameGenFlagFlowPrior = 1u << 22;
inline constexpr std::uint32_t kFrameGenFlagFlowPriorFar = 1u << 24;
// With kFrameGenFlagFlowPrior, interpolating: the world's motion (input 3,
// fitted or the application's) is the prior's prediction for world content
// and the sky, while the filter moves no world content by it (extrapolating,
// kFrameGenFlagWorld gives the prior the world's motion as it is).
inline constexpr std::uint32_t kFrameGenFlagFlowPriorWorld = 1u << 25;
// Research (FrameGenTuning::flow_view_fine). Synthesis with the Flow view:
// each pixel tinted by its motion in pixels, in full from 2 pixels, instead
// of by its share of the view (tens of pixels before the tint shows): the
// sub-pixel motion that moves content between real and generated frames.
inline constexpr std::uint32_t kFrameGenFlagFlowFine = 1u << 23;
// Research (FrameGenViewRequest::implicit_near), never with
// kFrameGenFlagDepth. kFilter: input 4 holds the implicit near mask, and its
// near cells are cockpit content: they and the other cells vote only among
// their own kind (kFrameGenImplicitUseGroup), and with options.x
// kFrameGenImplicitFilterHold they keep no residual flow unless no motion
// matches clearly worse (kFrameGenImplicitUseHold). Without depth nothing
// takes the head's translation out of cockpit content, so it is held only
// where that leaves it still: extrapolating (the cover filter too), on frames
// the head moved so little that content at a cockpit's usual distance
// (kFrameGenImplicitCockpit meters) shifted less than
// kFrameGenImplicitStillPixels, the shortest vector the hold's keep test
// keeps (FrameGenImplicitStill). Replays of MSFS captures with the depth
// withheld: held whatever the head did, bad pixels rose 0.06 to 0.30 points
// extrapolating (0.15 on frames it moved 1.3 mm, 4 pixels); held on frames
// it moved 0.4 mm (1.2 pixels), they fell 0.02. A Star Citizen capture's
// rose 0.07 held on a still head: near content is not always fixed in the
// application's space (on foot it is the floor and the walls), so the hold
// is not among the default uses. Synthesis: input 5 holds it, and
// kFrameGenFlagResampleNear's near content is the mask's
// (kFrameGenImplicitUseResample).
inline constexpr std::uint32_t kFrameGenFlagImplicitNear = 1u << 27;
// Research (FrameGenTuning::layers and FrameGenTuning::edges): the research
// synthesis passes (kSynthesizeUnorm8Layers, kSynthesizeFloat16Layers) take
// their switches in options[2], never options[1]: the plan picks those passes
// for them alone, so options[2]'s high half (the sharpening's amount in the
// plain passes) is free there, and options[1]'s flag bits stay for the passes
// every frame runs. options[2] there: bits 0-3 the diagnostic view, 4-9 and
// 10-15 the layers' thresholds, 16-23 the flags below, 24-27 and 28-31 the
// edges' biases.
// Synthesis, interpolating a view without depth: content that zero motion
// explains (head-fixed: the cockpit) is drawn in front of the world, and
// world content one real frame shows behind it is read from that frame alone
// (Layers in framegen.hlsl). Never with kFrameGenFlagDepth: depth orders the
// two itself.
inline constexpr std::uint32_t kFrameGenFlagLayers = 1u << 16;
// With it, options[2] bits 4-9 the error under which zero motion explains a
// pixel (head-fixed content), bits 10-15 how much worse than the chosen
// vector's error it may be (offset by 32), both in steps of
// kFrameGenLayersStep; 63 there: any.
inline constexpr std::uint32_t kFrameGenLayersStillShift = 4u;
inline constexpr std::uint32_t kFrameGenLayersMarginShift = 10u;
// With it: world content is never read from one real frame alone (the still
// layer's rule only).
inline constexpr std::uint32_t kFrameGenFlagLayersNoCover = 1u << 17;
// With it: a read counts as landing on head-fixed content only where the
// candidate's own motion does not explain the content there as well.
inline constexpr std::uint32_t kFrameGenFlagLayersStrict = 1u << 18;
// With it: where the chosen vector's frames disagree, the vectors of cells a
// few cells away are candidates too.
inline constexpr std::uint32_t kFrameGenFlagLayersWide = 1u << 19;
inline constexpr float kFrameGenLayersStep = 0.005f;
struct FrameGenLayers {
    bool enabled{false};
    float still{0.04f};
    std::optional<float> margin; // none: zero motion's error alone decides
    bool no_cover{false};    // kFrameGenFlagLayersNoCover
    bool extrapolate{false}; // extrapolated frames too, not only interpolated ones
    bool strict{false};      // kFrameGenFlagLayersStrict
    bool wide{false};        // kFrameGenFlagLayersWide
    bool rotation{false};    // the still test by the head's rotation alone, no translation
};
// VECTORXR_FRAMEGEN_SYNTH_LAYERS: "1" (the defaults), or
// "<still>[,<margin>|any[,<words>]]" with the words nocover, strict, wide,
// rotation and extrapolate joined by '+'; anything else is off.
FrameGenLayers ParseFrameGenLayers(const std::string& text);
// Research (FrameGenTuning::edges), the research synthesis passes, a view
// without depth: at a motion boundary each pixel chooses its vector among
// the cells around it (the 3x3 around its own cell and two cells each way
// along the boundary's normal, besides the usual candidates) by how well the
// two real frames agree over a small cross of pixels around it, not at the
// pixel alone (Edges in framegen.hlsl). A flow cell straddling a strut
// carries one vector; the world's own vector lies a cell or two out.
inline constexpr std::uint32_t kFrameGenFlagEdges = 1u << 20;
// With it: where even the chosen vector's frames disagree and the newest
// frame shows something else moving at its read, which that motion tracks
// exactly there (an occluder, not a translucent blend of two motions), the
// content is being covered: the previous frame alone.
inline constexpr std::uint32_t kFrameGenFlagEdgesOneSided = 1u << 21;
// Bits 22-23: where the usual choice's frames already agree within
// kFrameGenEdgesKeep[level] at the pixel, the pixel keeps it (0: never). A
// translucent banner over still sky is a boundary of spurious flow, and
// choosing anew there over more vectors moved its edges (DCS 215133: foreign
// pixels in the banner's box 0.08 -> 0.40%). (Scoring the pixel alone, as the
// usual choice does, instead of the cross was measured worse; so were cells
// along the normal left out: neither is a switch.)
inline constexpr std::uint32_t kFrameGenEdgesKeepShift = 22u;
inline constexpr float kFrameGenEdgesKeep[4] = {0.0f, 0.03f, 0.05f, 0.08f};
inline constexpr std::uint32_t kFrameGenEdgesBiasShift = 24u;    // the 3x3's bias, 4 bits
inline constexpr std::uint32_t kFrameGenEdgesFarBiasShift = 28u; // the normal's cells', 4 bits
inline constexpr float kFrameGenEdgesStep = 0.0025f;
struct FrameGenEdges {
    bool enabled{false};
    float bias{0.01f};     // the 3x3 cells' vectors over the pixel's own candidates
    float far_bias{0.02f}; // the cells along the normal
    bool one_sided{false}; // kFrameGenFlagEdgesOneSided
    std::uint32_t keep{0}; // kFrameGenEdgesKeep's level, 0 to 3
    bool extrapolate{true};
};
// VECTORXR_FRAMEGEN_SYNTH_EDGES: "1" (the defaults), or
// "<bias>[,<far bias>[,<words>]]" (each 0 to 0.0375) with the words onesided,
// keep1, keep2 or keep3 (kFrameGenEdgesKeep's level) and interpolate (not
// extrapolated frames) joined by '+'; anything else is off.
FrameGenEdges ParseFrameGenEdges(const std::string& text);
// What a profile's refineMotionEdges turns on (FrameGenSettings::refine_motion_edges):
// on DCS replays with the flow prior and shortest search, bad pixels lower on
// all 15 captures (median -0.057 points interpolating), the thin structures'
// foreign pixels down; about 0.2 ms more per generated frame at 4608x3748.
inline constexpr const char* kFrameGenEdgesSetting = "0.03,0.0375,onesided";
// Research (FrameGenTuning::filter_split), kFilter: where a cell's 3x3 holds
// both still cells (residual motion under options[0] bits 8-15 quarter
// pixels, full resolution) and moving ones (over twice that), each votes in
// the median among its own kind only, as cockpit and scenery cells do with
// depth: a strut's cells do not drag the terrain beside them toward zero, nor
// the terrain smear the strut.
inline constexpr std::uint32_t kFrameGenFlagFilterSplit = 1u << 30;
inline constexpr std::uint32_t kFrameGenFilterSplitShift = 8u;
// VECTORXR_FRAMEGEN_FILTER_SPLIT: "1" (1 px) or the still motion in pixels
// (0.25 to 60); anything else is off (0).
float ParseFrameGenFilterSplit(const std::string& text);
// Research (FrameGenTuning::flow_shortest), kSearch only: the shortest
// displacement whose cost is within tuning.y plus tuning.z times the lowest
// cost of the lowest, the cheaper of equal lengths.
inline constexpr std::uint32_t kFrameGenFlagFlowShortest = 1u << 28;
// Research (FrameGenTuning::flow_evidence), the final level's kRefine only:
// a cell's cost carries how ambiguous its match is, 0 to 1 by how little the
// costs one texel either way rise above it (full at no rise, none from
// tuning.w), times the float whose bits are options.x.
inline constexpr std::uint32_t kFrameGenFlagFlowEvidence = 1u << 29;
inline constexpr std::uint32_t kFrameGenImplicitFilterHold = 2u;
inline constexpr float kFrameGenImplicitCockpit = 0.7f;
inline constexpr float kFrameGenImplicitStillPixels = 2.0f;
// What reads the mask (FrameGenViewRequest::implicit_uses).
inline constexpr std::uint8_t kFrameGenImplicitUseGroup = 1;
inline constexpr std::uint8_t kFrameGenImplicitUseHold = 2;
inline constexpr std::uint8_t kFrameGenImplicitUseResample = 4;
inline constexpr std::uint8_t kFrameGenImplicitUseDefault = kFrameGenImplicitUseGroup | kFrameGenImplicitUseResample;
// The uses VECTORXR_FRAMEGEN_DEPTH_IMPLICIT names: "1" the default ones, or
// any of group, hold and resample joined by '+' ("mask": none, the mask is
// built and nothing reads it); nullopt for anything else (off).
std::optional<std::uint8_t> ParseFrameGenImplicitUses(const std::string& value);
// The mask's grid and the stereo sweep's (pyramid levels: an eighth and a
// sixteenth of the view), the sweep's hypotheses (one disparity pixel of its
// level apart, the first one step behind infinitely far) in an atlas of four
// a texel, and the parallax sweep's at most, likewise.
inline constexpr std::uint8_t kFrameGenImplicitLevel = 3;
inline constexpr std::uint8_t kFrameGenImplicitStereoLevel = 4;
inline constexpr std::uint32_t kFrameGenImplicitHypotheses = 64;
inline constexpr std::uint32_t kFrameGenImplicitStereoColumns = 4;
inline constexpr std::uint32_t kFrameGenImplicitStereoRows = 4;
inline constexpr std::uint32_t kFrameGenImplicitParallaxHypotheses = 32;
inline constexpr std::uint32_t kFrameGenImplicitParallaxColumns = 4;
inline constexpr std::uint32_t kFrameGenImplicitParallaxRows = 2;
// kImplicitFuse's options.w: the stereo label is in input 1, the parallax
// sums in input 0, the frame before's mask in input 4.
inline constexpr std::uint32_t kFrameGenImplicitStereo = 1u;
inline constexpr std::uint32_t kFrameGenImplicitParallax = 2u;
inline constexpr std::uint32_t kFrameGenImplicitHistory = 4u;
// A cell's class by a cue (the stereo label's y; the mask word's fields).
inline constexpr std::uint32_t kFrameGenImplicitClassUnknown = 0u;
inline constexpr std::uint32_t kFrameGenImplicitClassNear = 1u; // nearer than 4 m
inline constexpr std::uint32_t kFrameGenImplicitClassMid = 2u;
inline constexpr std::uint32_t kFrameGenImplicitClassFar = 3u; // 30 m and beyond (by parallax: beyond 4 m)
// The mask's word: bits 0-3 how sure the cell is near (0: not near, which is
// all the filter and synthesis read), 4-5 this frame's fused class, 6-7 its
// stereo class, 8-9 its parallax class, 10-15 the near votes and 16-21 the
// far votes carried over frames (in eighths), 22-31 the inverse depth the
// votes are carried with (1/128 per meter).
inline constexpr std::uint32_t kFrameGenImplicitNearMask = 15u;
inline constexpr std::uint32_t kFrameGenImplicitFusedShift = 4u;
inline constexpr std::uint32_t kFrameGenImplicitStereoShift = 6u;
inline constexpr std::uint32_t kFrameGenImplicitParallaxShift = 8u;
inline constexpr std::uint32_t kFrameGenImplicitNearVotesShift = 10u;
inline constexpr std::uint32_t kFrameGenImplicitFarVotesShift = 16u;
inline constexpr std::uint32_t kFrameGenImplicitInverseShift = 22u;
// World motion: samples per side of the fit's grid, and its iterations.
inline constexpr std::uint32_t kFrameGenWorldGrid = 128u;
// The trust vote's tile side in half-resolution texels (FG_TRUST_TILE):
// kTrustUpdate counts a tile per thread group.
inline constexpr std::uint32_t kFrameGenTrustTile = 8u;
// kTrustSurface's texels per thread each way (FG_SURFACE_SPAN): a thread a
// texel, its thread groups' launches cost more than its work.
inline constexpr std::uint32_t kFrameGenTrustSurfaceSpan = 4u;
// kTrustResolve's (FG_RESOLVE_SPAN), likewise; a thread group reads the
// stereo scale votes of its tiles and two around them each way, one a thread.
inline constexpr std::uint32_t kFrameGenTrustResolveSpan = 4u;
// kDepthScales texels per tile.
inline constexpr std::uint32_t kFrameGenDepthScaleTexels = 3u;
// kTrustResolve's and kTrustSurface's options.x: this frame's stereo scale
// vote is in their t2.
inline constexpr std::uint32_t kFrameGenResolveScale = 1u;
// kDepthScaleVote's options.x: the second stage (the votes neighbours agree with).
inline constexpr std::uint32_t kFrameGenScaleAccept = 1u;
inline constexpr std::uint32_t kFrameGenWorldIterations = 3u;
// kTrustUpdate's options.x: this frame's stereo evidence is in the newest
// trust texture, last frame's scores are valid, the previous frame is.
inline constexpr std::uint32_t kFrameGenTrustStereo = 1u;
inline constexpr std::uint32_t kFrameGenTrustHistory = 2u;
inline constexpr std::uint32_t kFrameGenTrustMotion = 4u;
inline constexpr std::uint32_t kFrameGenThreadGroupSize = 8u;
static_assert(kFrameGenTrustTile == kFrameGenThreadGroupSize, "kTrustUpdate counts a tile per thread group");
inline constexpr std::uint8_t kFrameGenPyramidLevels = 5;
inline constexpr std::uint32_t kFrameGenSearchRadius = 6;
// Generated frames per real frame at most (a 4x multiplier).
inline constexpr std::size_t kFrameGenMaxGenerated = 4;
// Eye movement (meters) below which generated frames are not shifted: a
// fraction of a pixel even for content a hand's width away.
inline constexpr float kFrameGenMinimumShift = 5e-5f;
// A generated frame gets an eye-shift map of its own once its eye is this
// far (meters) from where the last map was built for: closer, it scales
// that map (a few pixels of near edge at most), as each map costs about a
// fifth of a millisecond per eye at headset resolution.
inline constexpr float kFrameGenShiftRebuild = 7.5e-4f;

struct FrameGenDispatch {
    FrameGenPass pass{FrameGenPass::kLuma};
    // Sampled textures t0-t5; only Direct3D 12 binds the fifth and sixth
    // (the eye-shift map, used with depth).
    std::array<FrameGenTexture, 6> inputs{};
    std::array<FrameGenTexture, 2> outputs{};
    std::uint32_t width{0};  // threads, not groups
    std::uint32_t height{0};
    FrameGenConstants constants{};
    // After this dispatch, copy the output texture to every generated-frame
    // output whose bit is set.
    std::uint8_t copy_mask{0};
    // Stage 6 (Lead, Direct3D 12): kFrameGenPredicateSkip where the frame's
    // verdict lets the game's vectors be used, kFrameGenPredicateSet for the
    // dispatch whose output is that predicate (see kFrameGenPredicateNone).
    std::uint8_t predicate{0};
};

enum class FrameGenOutputKind : std::uint8_t {
    kSrgb8,  // 8-bit sRGB swapchain: the shader encodes, the copy moves raw bits
    kUnorm8, // 8-bit UNORM swapchain: values pass through unchanged
    kFloat16,
};

struct FrameGenExtent {
    std::uint32_t width{0};
    std::uint32_t height{0};
};

// The trust vote's tiles over a half-resolution extent.
inline FrameGenExtent FrameGenTrustTiles(FrameGenExtent half) {
    return {(half.width + kFrameGenTrustTile - 1) / kFrameGenTrustTile,
            (half.height + kFrameGenTrustTile - 1) / kFrameGenTrustTile};
}

// Quad views: each eye's image is composed from a peripheral view and a
// focus view inset where its field of view lands, as the layer's quad views
// compositor composes them.
struct FrameGenFov {
    float left{0.0f}; // radians, XrFovf order
    float right{0.0f};
    float up{0.0f};
    float down{0.0f};
};

// Edge fill (FrameGenSettings::edge_fill): the runtime turns each frame it is
// given to where the head is when it shows it, and where it turns past the
// frame's edge it has nothing to show (black on the leading edge of a fast
// turn, widest for generated frames, which keep their real frame's pose).
// Output images are made wider than the frame by a margin each side, the
// margin filled with the frame's nearest edge (FrameGenImage::content), and
// submitted with the field of view widened to match: the runtime then turns
// a smeared edge into view instead of black. Margins in pixels.
struct FrameGenEdgeMargins {
    std::uint32_t left{0};
    std::uint32_t right{0};
    std::uint32_t up{0};
    std::uint32_t down{0};
    bool Any() const { return left || right || up || down; }
    bool operator==(const FrameGenEdgeMargins& other) const {
        return left == other.left && right == other.right && up == other.up && down == other.down;
    }
    bool operator!=(const FrameGenEdgeMargins& other) const { return !(*this == other); }
};

// The margin each side the fill adds by default: degrees beyond each edge
// (VECTORXR_FRAMEGEN_EDGE_FILL=h[,v] in the research file changes them).
inline constexpr float kFrameGenEdgeFillHorizontalDegrees = 3.0f;
inline constexpr float kFrameGenEdgeFillVerticalDegrees = 1.5f;
// Output images are never made wider or taller than this (Direct3D 12's
// largest texture); margins shrink alike to fit.
inline constexpr std::uint32_t kFrameGenEdgeFillMaxExtent = 16384;

// The margins widening a frame of `extent` with field of view `fov` by
// `horizontal_degrees` beyond its left and right edges and
// `vertical_degrees` beyond its top and bottom, at the frame's own pixel
// spacing (the image stays one projection, its tangents spaced alike): no
// edge goes past 85 degrees off the view axis, no margin is wider than half
// the frame, and the image fits kFrameGenEdgeFillMaxExtent. None for a field
// of view that is not one (right not right of left, up not above down).
FrameGenEdgeMargins FrameGenEdgeFillMargins(const FrameGenFov& fov, FrameGenExtent extent, float horizontal_degrees,
                                            float vertical_degrees);
// The widened image's field of view: the frame's, its tangents carried on
// across each margin at the frame's spacing (what the margins' pixels show).
FrameGenFov FrameGenEdgeFillFov(const FrameGenFov& fov, FrameGenExtent extent, const FrameGenEdgeMargins& margins);
// Parses VECTORXR_FRAMEGEN_EDGE_FILL: "h" or "h,v" degrees (0-15 each; one
// value for both). Nullopt for anything else.
std::optional<std::array<float, 2>> ParseFrameGenEdgeFillDegrees(const std::string& value);

// The quad views diagnostic overlay over one composed eye, drawn last, as the
// layer's Direct3D 11 compositor draws it (QuadViewsD3D11ShaderSource): the
// periphery, blend band and inset tinted, the inset's outline and the band's
// inner edge, and markers for the head's centre, the configured offset and the
// gaze. Drawn into the composed image only, never into a view whose motion is
// measured. Positions are in output uv.
struct FrameGenComposeOverlay {
    bool shown{false};
    bool eye_tracking{false}; // the inset follows the eyes: its outline turns red without a gaze
    bool gaze{false};         // eye tracking had a gaze for the frame: its markers are drawn
    std::array<float, 4> gaze_markers{};      // the raw gaze (xy) and the smoothed gaze (zw)
    std::array<float, 4> reference_markers{}; // the head's centre (xy) and the configured offset (zw)
};

struct FrameGenComposeEye {
    std::uint32_t peripheral{0};                  // analyzed view indices
    std::uint32_t focus{0};
    std::array<float, 4> focus_rect{};            // left, top, right, bottom in output uv
    std::array<float, 2> feather{};               // the blend band in output uv
    float sharpen{0.0f};                          // 0-1
    std::array<float, 2> focus_texel{};           // 1 / the focus view's extent
    std::array<float, 2> output_pixel_in_focus{}; // one output pixel in focus uv
    FrameGenComposeOverlay overlay;               // drawn over the eye when shown
};

// The compose draw's options.x with the overlay shown (FrameGenComposeOverlay).
inline constexpr std::uint32_t kFrameGenComposeOverlay = 1u;
inline constexpr std::uint32_t kFrameGenComposeOverlayEyeTracking = 2u;
inline constexpr std::uint32_t kFrameGenComposeOverlayGaze = 4u;

struct FrameGenComposition {
    FrameGenExtent output;                // each eye's composed image
    std::vector<FrameGenComposeEye> eyes; // one per output image, in output order
};

// Exactly the Direct3D 11 compositor's focus rectangle (bit for bit:
// computed in double, rounded to float where it rounds) from the full and
// focus fields of view, the composed image's and the focus view's extents.
// The view indices are left 0 for the caller.
FrameGenComposeEye BuildFrameGenComposeEye(const FrameGenFov& full, const FrameGenFov& focus, FrameGenExtent output,
                                           FrameGenExtent focus_extent, double transition_percent,
                                           double sharpness_percent);
// The compose draw's constants: fov_current = focus_rect; fov_previous =
// {feather, sharpen, 0}; rot0 = {focus_texel, output_pixel_in_focus};
// size = {output.width, output.height, 0, 0}; options = 0. With the overlay
// shown: options.x its kFrameGenComposeOverlay flags, rot1 its gaze markers,
// rot2 its reference markers, tuning.xy one output pixel in output uv (as
// the Direct3D 11 compositor computes it).
FrameGenConstants BuildFrameGenComposeConstants(const FrameGenComposeEye& eye, FrameGenExtent output);

// Pose data for one projection view: unit quaternion (x, y, z, w), position
// in meters and the four FOV angles in radians, as submitted in
// XrCompositionLayerProjectionView.
struct FrameGenViewGeometry {
    std::array<float, 4> orientation{0.0f, 0.0f, 0.0f, 1.0f};
    std::array<float, 3> position{0.0f, 0.0f, 0.0f};
    float angle_left{0.0f};
    float angle_right{0.0f};
    float angle_up{0.0f};
    float angle_down{0.0f};
};

// How a game's motion vector image holds its vectors (XR_FB_space_warp,
// XR_EXT_frame_synthesis), whatever the API: a texel's rgb as it is (FB), or
// rgb * scale + offset (EXT; `two_d`: rg alone, USE_2D_MOTION_VECTOR).
struct FrameGenMotionEncoding {
    bool ext{false};
    std::array<float, 3> scale{1.0f, 1.0f, 1.0f};
    std::array<float, 3> offset{0.0f, 0.0f, 0.0f};
    bool two_d{false};
};

struct FrameGenViewRequest {
    FrameGenExtent extent;
    FrameGenOutputKind output{FrameGenOutputKind::kSrgb8};
    // False writes the newest frame unchanged (priming, discontinuity, or a
    // view whose geometry changed); the flow passes are skipped.
    bool synthesize{false};
    // False when last submission's filtered flow belongs to another view
    // geometry or quality and must not seed this frame's search.
    bool temporal{false};
    // The newest frame's depth was captured for this view: content fixed
    // relative to the head's reference space (a cockpit) then lines up
    // exactly, and the flow holds only motion relative to that space.
    bool depth{false};
    FrameGenViewGeometry newest;
    FrameGenViewGeometry previous;
    // With depth: how far the eye moves per unit of generated-frame time
    // (FrameGenTuning::fractions past the newest frame when extrapolating,
    // 1 - fraction before it when interpolating), in meters in the newest
    // view's space. Generated frames then show trusted cockpit content from
    // where the eye will be: runtimes that only rotate frames never correct
    // head translation, so near content would jump at the real frame rate.
    std::array<float, 3> shift{0.0f, 0.0f, 0.0f};
    // Set by backends: this frame's stereo trust evidence was recorded for
    // the view (kDepthTrust), and last frame's trust scores are valid.
    bool trust_stereo{false};
    bool trust_history{false};
    // Set by backends: the previous frame's depth was used and kept
    // (kDepthPrevious), so content it did not see can be told apart.
    bool depth_previous{false};
    // Set by backends (research, VECTORXR_FRAMEGEN_DEPTH_HIDERS=all): world
    // content (beyond 30 m) in the previous frame's depth hides what lies
    // behind it too, as through 0.22.0. It moves with the vehicle, so in a
    // turn distant terrain counts as unseen though nothing hid it.
    bool world_hides{false};
    // Set by backends: the optical flow hardware already matched this frame
    // and the previous one as rendered (kFlowPackRaw at capture), so the plan
    // packs nothing and kFlowUnpack takes the head movement out.
    bool hardware_raw{false};
    // Set by backends (with depth): world content (beyond 30 m) moves with
    // one rotation and translation fitted to its measured flow, instead of
    // the flow itself (kWorldReduce, kWorldSolve).
    bool world_motion{false};
    // Engine motion vectors (the presenter's frame gates): this frame's
    // vectors and the frame before's pair, Pivot's change to the views held
    // still between them, and neither frame came with a camera cut, a
    // depth encoding change, a pause or a new swapchain. Only such frames
    // may calibrate the vectors' convention.
    bool engine_calibrate{false};
    // Stage 3 (FrameGenTuning::engine_mode from kObserve): no frame gate
    // holds this frame's vectors back, so their evidence is taken. The
    // presenter asks; the backend confirms for every view or none (each
    // view's vectors captured for this frame, its depth in use).
    bool engine_motion{false};
    // The poses the game rendered this frame and the frame before with
    // (before Pivot's change). With engine_lag, the head turned 2 degrees a
    // frame faster or slower than the frame before (both frames may
    // calibrate): the vectors are fitted against the pair before as well
    // (game_previous after game_before), which fits better when they come a
    // frame late.
    FrameGenViewGeometry game_newest;
    FrameGenViewGeometry game_previous;
    bool engine_lag{false};
    FrameGenViewGeometry game_before;
    // Stage 4: how the application's space moved from the frame before
    // (appSpaceDeltaPose, the same on every view: a still world point is
    // X(N) = R(delta_orientation) X(N-1) + delta_position in it), with
    // game_newest and game_previous. The presenter sets it for frames paired
    // with the frame before's record, without a camera cut or FRAME_SKIP,
    // whatever their vectors show: the world's motion follows from it
    // (FrameGenTuning::world_delta).
    bool app_delta{false};
    std::array<float, 4> delta_orientation{0.0f, 0.0f, 0.0f, 1.0f};
    std::array<float, 3> delta_position{0.0f, 0.0f, 0.0f};
    // Set by backends with engine_motion: how the captured vectors decode,
    // the images the newest and the previous raw fields were resampled from
    // (their censuses' stale test), the vectors' region (its extent), and
    // whether the previous field holds the frame before's vectors.
    FrameGenMotionEncoding engine_encoding;
    std::array<std::uint32_t, 2> engine_images{};
    FrameGenExtent engine_vectors;
    bool engine_previous{false};
    // Set by backends with engine_motion from kAssist: the tiles' trust in
    // the vectors from the frame before is in kEngineTilesPrevious (none
    // after a discontinuity: each tile starts at half).
    bool engine_tiles{false};
    // Set by backends after the analysis (stage 7, FrameGenTuning::
    // engine_map): the frame's world motion was kept beside its labels
    // (kWorldParamsNewest), for the engine motion map of the frames written
    // from it.
    bool engine_world{false};
    // Research, set by backends (Direct3D 12, VECTORXR_FRAMEGEN_DEPTH_IMPLICIT=1)
    // for a view without usable depth this frame, never with `depth`: the
    // implicit near mask is built for the frame (kImplicitNear), and the
    // filter and the frames written from the frame read it
    // (kFrameGenFlagImplicitNear). implicit_stereo: the view's stereo partner
    // (the other eye's view of its pair; its pose and extent here) is
    // measured this frame too, so the stereo sweep runs. implicit_history:
    // the frame before's mask is this view's, in the ring's previous slot.
    bool implicit_near{false};
    std::uint8_t implicit_uses{0}; // kFrameGenImplicitUse*: what reads it
    bool implicit_stereo{false};
    bool implicit_history{false};
    FrameGenViewGeometry implicit_partner;
    FrameGenExtent implicit_partner_extent;
};

// How far Frame Generation goes with a game's motion vectors
// (VECTORXR_FRAMEGEN_ENGINE_MV). The census fingerprints the images and
// samples them every frame (stage 0); the capture resamples the image a
// frame's vectors are in to each eye's half-resolution grid as well, with
// a census of that image (of every image while it is not known which one,
// and every 30th frame) (stage 2); observe takes the evidence on each
// frame's vectors as well, works out their convention from it
// (FrameGenEngineValidator) and judges each frame by it (stage 3).
// Generated frames are made as without them in all three. Assist (stage 5)
// measures the flow as before and takes the vectors per flow cell where the
// luma follows them better, on frames whose verdict lets them be used: the
// measured flow, bit for bit, on the others. Interpolating, the mode goes no
// further than assist. Lead (stage 6) takes the vectors first on frames
// whose verdict lets them be used, with the measured passes recorded for
// those whose verdict does not and skipped on the GPU otherwise; the
// optical flow hardware is not used for those frames.
enum class FrameGenEngineMode : std::uint8_t {
    kOff,
    kCensus,
    kCapture,
    kObserve,
    kAssist,
    kLead,
};

const char* ToString(FrameGenEngineMode mode); // "off", "census", ...
// "off", "census", "capture", "observe", "assist" or "lead" (any case);
// anything else is off.
FrameGenEngineMode ParseFrameGenEngineMode(const char* value);

// What a game's motion vectors leave of the movement.
enum class FrameGenEngineCamera : std::uint8_t {
    kIncluded,     // the head's movement and the application's (the specification's intent)
    kRotationOnly, // the head's rotation alone
    kExcluded,     // the application's movement only: head movement removed
    kObjectOnly,   // objects' own movement only
};
const char* ToString(FrameGenEngineCamera camera);

// How a game's decoded vectors e relate to the movement: in D3D NDC (x
// right, y up), the current frame minus the previous one, n = gain *
// (e - offset) per axis, leaving `camera` of the movement in; with `jitter`,
// each frame's vectors carry a bias of their own (a jittered projection),
// which the GPU measures on still content and takes out. `offset` is a bias
// they all carry alike (in e's units; none when jittered: the frame's bias
// holds it).
struct FrameGenEngineConvention {
    std::array<float, 2> gain{1.0f, 1.0f};
    FrameGenEngineCamera camera{FrameGenEngineCamera::kIncluded};
    bool jitter{false};
    std::array<float, 2> offset{0.0f, 0.0f};
};
// The same gains (to a thousandth) and camera; the jitter and offset aside.
bool SameFrameGenEngineConvention(const FrameGenEngineConvention& a, const FrameGenEngineConvention& b);
// Stage 7 (VECTORXR_FRAMEGEN_ENGINE_MAP): extrapolated frames of a real
// frame whose flow cells the game's vectors labelled move its content with
// a depth test by each texel's label (the head's movement holds it, the
// world's moves it by the world's motion at its own depth, its own by its
// flow; the distance's rules elsewhere), in a motion map of their own beside
// the eye-shift map (separate), or in one map with the eye's offset added
// in place of both (merged).
enum class FrameGenEngineMap : std::uint8_t {
    kOff,
    kSeparate,
    kMerged,
};
const char* ToString(FrameGenEngineMap map); // "off", "separate", "merged"
// "separate" or "merged" (any case); anything else is off.
FrameGenEngineMap ParseFrameGenEngineMap(const std::string& value);
// Research (VECTORXR_FRAMEGEN_SYNTH_RESAMPLE, the head-motion shimmer
// design's fix A): how synthesis reads the real frames' colour where it moves
// content by a fraction of a pixel. One bilinear tap (the default) keeps
// least of their fine detail halfway between texels; Catmull-Rom keeps more,
// with five bilinear taps (the 4x4 filter's corners dropped) or nine (all
// of it, kCubicWide).
enum class FrameGenResample : std::uint8_t {
    kBilinear,
    kCubic,
    kCubicWide,
};
const char* ToString(FrameGenResample resample); // "bilinear", "cubic", "cubic9"
struct FrameGenResampleChoice {
    FrameGenResample resample{FrameGenResample::kBilinear};
    // The previous real frame too (interpolating), not the newest alone.
    bool previous{false};
    // Near content only (kFrameGenFlagResampleNear): the cockpit, where the
    // detail shows, bilinear past it, where the flow's sub-pixel noise and
    // edges landing a fraction of a pixel off cost more than detail gains.
    bool near_only{false};
};
// "cubic" or "cubic9" (any case) for both real frames, "cubic-newest" or
// "cubic9-newest" for the newest alone, each with "-near" for near content
// only ("cubic-near", "cubic-newest-near"); anything else is bilinear.
FrameGenResampleChoice ParseFrameGenResample(const std::string& value);
// Research (VECTORXR_FRAMEGEN_SYNTH_SHARPEN, the head-motion shimmer
// design): the Interpolate blend's sharpening amount, a number (at most 2);
// anything else, or a negative one, is 0 (off).
float ParseFrameGenSharpen(const std::string& value);
// Research (VECTORXR_FRAMEGEN_SYNTH_PROP, the GB10 sweep's stage P1): the
// prop hold (kFrameGenFlagPropHold) and its threshold and margin.
struct FrameGenPropHold {
    bool enabled{false};
    float threshold{0.06f};
    float margin{0.02f};
};
// "hold-still" (any case), optionally ":<threshold>,<margin>" (each 0 to
// 0.315, rounded to kFrameGenPropStep; a missing or bad one keeps its
// default); anything else is off.
FrameGenPropHold ParseFrameGenPropHold(const std::string& value);
// Research (VECTORXR_FRAMEGEN_FLOW_PRIOR, the head-motion shimmer
// diagnosis's hypothesis E): the filter's prior for content with nothing to
// track (kFrameGenFlagFlowPrior). Shader flow on flat sky matches any vector
// about as well as none (p95 20-46 px with the world still), and the C172's
// prop disc, a faint darkening over the sky without depth, finds aliases up to
// 300 px away that carry world-locked markers and haze across the sky.
// There a measured vector further from the predicted motion than the head's
// movement moves content without depth half a meter away (its parallax:
// MSFS draws parts of the airframe without depth) is kept only where its
// cost beats no motion's by `share` of it plus `margin` plus `per_pixel` for
// each full-resolution pixel past that (luma units, as the flow's costs);
// else the prediction is taken: no residual motion, or with the world's
// motion known (fitted, or the application's) the world's rotation for the
// sky, its whole motion for world content with depth.
struct FrameGenFlowPrior {
    bool enabled{false};
    bool distant{false}; // all world content without a world motion, at any distance
    // Only on frames whose appSpaceDeltaPose left the world still
    // (FrameGenWorldStill): in flight the replays' older MSFS captures lost
    // real motion to it (bad pixels +0.06 pp on 14 captures, up to +0.86 pp:
    // far terrain past the depth range turning with the aircraft, an
    // airframe part without depth moving by the head's parallax).
    bool still{false};
    float share{1.0f};
    float margin{0.002f};
    float per_pixel{0.001f};
    // Only where shader flow measured the motion (kFrameGenFlowPriorDefault):
    // hardware flow keeps its vectors.
    bool shader_only{false};
};
// "sky" (or "1", any case) for the sky and content without depth, "far" for
// all world content without a world motion, "sky-still" or "far-still" the
// same on still-world frames only; any may be followed by
// ":<share>,<margin>,<per pixel>" (each 0 to 10; a missing or bad one keeps
// its default). Anything else is off.
FrameGenFlowPrior ParseFrameGenFlowPrior(const std::string& value);
// Research (VECTORXR_FRAMEGEN_FLOW_SHORTEST): the shader flow's coarsest
// search takes the shortest displacement that matches within `tolerance` of
// luma plus `share` of the best cost of the best one, not the best itself
// (kFrameGenFlagFlowShortest). The pair has the head's rotation taken out, so
// most content moves little; on the luma blurred 32 times, sky, haze and grass
// match far displacements about as well as their own or better, and the
// refine levels below keep what it found: DCS captures with the head nearly
// still had the search's vectors at p95 160 to 200 pixels while the hardware's
// were 12. (A margin a found vector had to beat the inherited one by, on every
// level, did worse: it protected those vectors, or, strong enough to stop them,
// stopped real motion too.)
struct FrameGenFlowShortest {
    bool enabled{false};
    float tolerance{0.002f};
    float share{0.0f};
    // Nearest the median of the 3x3 cells' best displacements around instead
    // of shortest: content that really moves far moves far together (a quad
    // views capture moving 200 px lost 0.38 points of bad pixels to the
    // shortest at a tolerance of 0.012).
    bool toward_neighbours{false};
};
// "1" or "on" (any case) for the defaults, or "<tolerance>[,<share>[,median]]"
// (each 0 to 1; a missing or bad share keeps its default). Anything else is off.
FrameGenFlowShortest ParseFrameGenFlowShortest(const std::string& value);
// What FrameGenTuning holds when neither switch is set: the prior
// (VECTORXR_FRAMEGEN_FLOW_PRIOR=sky:0,0.002,0.0005) with the shortest search
// toward the neighbours' median (VECTORXR_FRAMEGEN_FLOW_SHORTEST=0.012,0,median).
// Replays of 15 DCS captures without depth (2026-11-21) had fewer bad pixels
// with the pair on all 15 (median -0.025 points, none worse), flat-region
// specks down on 12, MSFS with depth about unchanged; it costs about 0.04 ms
// per real frame at 4608x3748. The pair together: the shortest search alone
// lost 0.38 points on a quad views capture moving 200 pixels, and the prior
// alone lost 0.02 on the fast-turn capture. The prior only where shader flow
// measured the motion: on hardware flow's vectors it was no better (DCS stereo
// median unchanged, the fast turn +0.006; an MSFS capture without depth +0.029
// with more specks, one with depth -0.015).
inline constexpr FrameGenFlowPrior kFrameGenFlowPriorDefault{
    .enabled = true, .share = 0.0f, .margin = 0.002f, .per_pixel = 0.0005f, .shader_only = true};
inline constexpr FrameGenFlowShortest kFrameGenFlowShortestDefault{
    .enabled = true, .tolerance = 0.012f, .share = 0.0f, .toward_neighbours = true};
// Research (VECTORXR_FRAMEGEN_FLOW_EVIDENCE): confidence from how distinct a
// match is, not only how good (kFrameGenFlagFlowEvidence). A flat block
// matches every vector with a cost near zero, which read as full confidence:
// synthesis then followed a stray vector across the nearest edge. With it,
// the final refine adds up to `cost` to a cell's cost as the costs one
// match-level texel either way rise less than `sharpness` above its minimum;
// the filter's cost-weighted median then outvotes the cell by neighbours with
// evidence, and synthesis's cost confidence falls where all are ambiguous.
struct FrameGenFlowEvidence {
    bool enabled{false};
    float sharpness{0.004f};
    float cost{0.1f};
};
// "1" or "on" (any case) for the defaults, or "<sharpness>[,<cost>]" (each 0
// to 1, the sharpness above 0; a missing or bad cost keeps its default).
// Anything else is off.
FrameGenFlowEvidence ParseFrameGenFlowEvidence(const std::string& value);
// Research (VECTORXR_FRAMEGEN_FLOW_REACH): the coarsest level's search radius
// in its texels (32 full-resolution pixels each), kFrameGenSearchRadius (6)
// by default, up to kFrameGenSearchRadiusMost. A DCS capture of a low pass
// over a river (20261120-215809) moved the ground 300 to 450 pixels between
// adjacent frames after the head's rotation was taken out (the optical flow
// hardware's vectors); the shader flow's search stops at 192 a side.
inline constexpr std::uint32_t kFrameGenSearchRadiusMost = 12;
// A radius from 1 to kFrameGenSearchRadiusMost; anything else is 0 (the
// default radius).
std::uint32_t ParseFrameGenFlowReach(const std::string& value);
// Whether the application's movement (appSpaceDeltaPose) left the world
// still for the request's frame: under 5 mm and a rotation's quaternion
// vector part under 2.5e-4 (0.03 degrees). False where the request has none.
bool FrameGenWorldStill(const FrameGenViewRequest& request);
// Research (VECTORXR_FRAMEGEN_SYNTH_EYE, the head-motion shimmer diagnosis's
// hypothesis D): where a generated frame's eyes are put, from the real
// frames' eyes, each at its own display time (never one frame's pose for
// another's time). kVelocity, the default, keeps the eye moving as it did
// between the two newest real frames; kDamped moves it that way by a share of
// it (the share the eye's next movement kept of its last, measured on flight
// traces: 0.8-0.95); kTwoInterval at the velocity over the two intervals
// before; kQuadratic on the parabola through the three newest; kTwist turns
// the last movement on by the eye's last turn (constant velocity in the
// eye's own view, a turn about any pivot followed exactly). The session's
// summary measures each against the next real frame (eyePredictMissMm).
enum class FrameGenEyePredictor : std::uint8_t {
    kVelocity,
    kDamped,
    kTwoInterval,
    kQuadratic,
    kTwist,
};
const char* ToString(FrameGenEyePredictor predictor); // "velocity", "damped", "two", "quadratic", "twist"
struct FrameGenEyePrediction {
    FrameGenEyePredictor predictor{FrameGenEyePredictor::kVelocity};
    double damping{0.9}; // kDamped's share of the last movement
};
// "velocity", "damped" (0.9) or "damped:<share>" (0.5 to 1), "two", "quadratic"
// or "twist", any case; anything else is velocity.
FrameGenEyePrediction ParseFrameGenEyePrediction(const std::string& value);
// The real frames' eye at its display time.
struct FrameGenEyeSample {
    double time{0.0};                                  // seconds
    std::array<double, 3> position{0.0, 0.0, 0.0};     // meters
    std::array<float, 4> orientation{0.0f, 0.0f, 0.0f, 1.0f}; // x, y, z, w
};
// Where the eye is at `time` (seconds, after the newest sample's), from
// `count` consecutive real frames' eyes, oldest first (times increasing).
// kVelocity, kDamped and kTwist need two, kTwoInterval and kQuadratic three;
// with fewer the eye moves at its last velocity, with fewer than two (or
// times out of order) there is none. Everything but kQuadratic moves the eye
// in a straight line, as far per unit of time as at `time` itself: as a
// generated frame's eye shift does at any fraction.
std::optional<std::array<double, 3>> FrameGenPredictEye(const FrameGenEyePrediction& prediction,
                                                        const FrameGenEyeSample* samples, std::size_t count,
                                                        double time);
// Stage 9 (VECTORXR_FRAMEGEN_ENGINE_BRIDGE): a Vulkan game's motion vectors
// through the Vulkan bridge, whose runtime images hold them only after the
// bridge's copy. Released, the default: read at each release of them, after
// the copy. End (=end): images the game never acquires are also handed over
// at the frame's end (copied, then given back to the game's queue,
// VulkanBridge::EndFrameMotion), for a game that writes them without the
// swapchain calls. Off (=0): never, the session's records dropped (the kill
// switch).
enum class FrameGenEngineBridgeMode : std::uint8_t {
    kOff,
    kReleased,
    kEndFrame,
};
const char* ToString(FrameGenEngineBridgeMode mode); // "off", "released", "end"
// "0" or "off" is off, "end" the frame's end too (any case); anything else,
// none among it, released.
FrameGenEngineBridgeMode ParseFrameGenEngineBridgeMode(const std::string& value);

// "gx,gy,camera[,jitter]" (camera: included, rotation, excluded or objects),
// as VECTORXR_FRAMEGEN_ENGINE_MV_CONVENTION fixes one; none when it is not.
std::optional<FrameGenEngineConvention> ParseFrameGenEngineConvention(const std::string& text);
// The shaders' decode of raw vectors for a convention: tuning (A.x, A.y,
// B.x, B.y), the vector as rendered in uv (y down, current minus previous)
// being A * raw + B (raw: a texel's rg as the image holds it).
std::array<float, 4> FrameGenEngineDecode(const FrameGenEngineConvention& convention,
                                          const FrameGenMotionEncoding& encoding);

struct FrameGenTuning {
    FrameGenSynthesisMode mode{FrameGenSynthesisMode::kInterpolate};
    FrameGenFlowQuality quality{FrameGenFlowQuality::kBalanced};
    FrameGenDiagnosticView diagnostic{FrameGenDiagnosticView::kOff};
    // Cockpit detection (FrameGenSettings::cockpit_detection): the implicit
    // near mask for views without usable depth, read by its default uses
    // (kFrameGenImplicitUseDefault). VECTORXR_FRAMEGEN_DEPTH_IMPLICIT, when
    // set, decides instead.
    bool implicit_near{false};
    // Sharpening & Color's values (the color, and the sharpening of a
    // composed eye), for a backend that applies them to the frames it writes
    // just in time (FrameGenGpu::AppliesOutputColor). The presenter sets
    // them only for eyes composed from quad views, whose four views the
    // layer's own pass leaves alone; a stereo frame's images were processed
    // by that pass before they were captured, so its frames carry none
    // (never applied twice).
    FrameGenColor color;
    // Research: the Flow view tints sub-pixel motion too, in full at 2
    // pixels (kFrameGenFlagFlowFine; VECTORXR_FRAMEGEN_SYNTH_FLOW_VIEW=fine).
    bool flow_view_fine{false};
    // Research (the head-motion shimmer design), set by backends from their
    // switches: how synthesis reads the newest real frame's colour, and with
    // resample_previous the previous frame's too (kFrameGenFlagResample*;
    // VECTORXR_FRAMEGEN_SYNTH_RESAMPLE); and the eye-shift map read between
    // its texels on one surface (kFrameGenFlagShiftSmooth;
    // VECTORXR_FRAMEGEN_SYNTH_SHIFT=smooth). resample_near: the resampling
    // only for near content, with depth (kFrameGenFlagResampleNear).
    FrameGenResample resample{FrameGenResample::kBilinear};
    bool resample_previous{false};
    bool resample_near{false};
    // Research (VECTORXR_FRAMEGEN_SYNTH_SHARPEN), set by backends: the
    // Interpolate blend sharpened on near content, with depth, by this
    // amount (kFrameGenSharpenShift); 0 is off.
    float sharpen{0.0f};
    // Research (VECTORXR_FRAMEGEN_SYNTH_PROP), set by backends: content no
    // vector tracks over distant depth held to the newest frame on still-world
    // frames (kFrameGenFlagPropHold).
    FrameGenPropHold prop_hold;
    bool shift_smooth{false};
    // Hypothesis E: the filter keeps content with nothing to track on the
    // head's predicted motion (kFrameGenFlagFlowPrior), on shader flow by
    // default (kFrameGenFlowPriorDefault); backends set it from
    // VECTORXR_FRAMEGEN_FLOW_PRIOR when that is set (off: "off" or "0").
    FrameGenFlowPrior flow_prior{kFrameGenFlowPriorDefault};
    // The coarsest search's acceptable displacement nearest its neighbours'
    // (kFrameGenFlagFlowShortest), on by default (kFrameGenFlowShortestDefault);
    // backends set it from VECTORXR_FRAMEGEN_FLOW_SHORTEST when that is set
    // (off: "off").
    FrameGenFlowShortest flow_shortest{kFrameGenFlowShortestDefault};
    // Research (VECTORXR_FRAMEGEN_SYNTH_EDGES), set by backends: per-pixel
    // vector choice at motion boundaries where a view has no depth
    // (kFrameGenFlagEdges).
    FrameGenEdges edges;
    // Research (VECTORXR_FRAMEGEN_FILTER_SPLIT), set by backends: the still
    // motion in pixels under which the filter's median keeps still and moving
    // cells apart (kFrameGenFlagFilterSplit); 0 off.
    float filter_split{0.0f};
    // Research, set by backends from VECTORXR_FRAMEGEN_FLOW_EVIDENCE: the
    // final refine's costs carry how ambiguous each match is
    // (kFrameGenFlagFlowEvidence).
    FrameGenFlowEvidence flow_evidence;
    // Research, set by backends from VECTORXR_FRAMEGEN_FLOW_REACH: the
    // coarsest level's search radius (0: kFrameGenSearchRadius).
    std::uint32_t flow_reach{0};
    // Research (VECTORXR_FRAMEGEN_SYNTH_LAYERS), set by backends: head-fixed
    // content and the world drawn as two layers where a view interpolates
    // without depth (kFrameGenFlagLayers).
    FrameGenLayers layers;
    int artifact_suppression{50};
    int motion_limit_percent{10};
    // One entry per generated frame (`generated` of them). Interpolation:
    // generated time between the previous (0) and newest (1) real frames.
    // Extrapolation: distance past the newest frame, in units of the interval
    // between the two real frames. One flow field serves every fraction.
    std::array<float, kFrameGenMaxGenerated> fractions{0.5f, 0.5f, 0.5f, 0.5f};
    std::uint8_t generated{1};
    // The newest real frame pair's interval over the pair before's: last
    // pair's motion times this is what steady motion moves now.
    float interval_ratio{1.0f};
    // Motion measured by the GPU's optical flow hardware instead of block
    // matching (kFlowPack, the hardware, kFlowUnpack), at
    // kFrameGenHardwareFlowLevel whatever the quality.
    bool hardware_flow{false};
    // The last generated frame is a spare, shown only when the next real
    // frame is late: it reuses the frame before's eye-shift map.
    bool spare{false};
    // Just-in-time synthesis (FrameGenGpu::Synthesize): this submission only
    // measures and filters motion (`generated` is ignored); each generated
    // frame is written later, one at a time, right before its refresh.
    bool analyze_only{false};
    // With analyze_only, interpolating: also filter the flow for
    // extrapolation (kFilteredCover), so a refresh the next real frame is
    // late for shows motion past the newest frame instead of repeating it.
    bool cover{false};
    // Interpolating with depth: at a motion boundary where no vector has
    // both real frames agree, content only one of them sees (newly revealed
    // or being covered) is shown from that one alone, ordered by depth.
    bool occlusion{true};
    // Research: where interpolated motion is not trusted, fade between the
    // two real frames instead of showing the newest one.
    bool cross_fade{false};
    // With depth, at a motion boundary: a candidate vector measured on
    // another surface than the content it would carry costs more (depth
    // engine mk2, M4.2; research, off by default).
    bool depth_match{false};
    // With depth: content with a motion model (head-fixed nearer than 4 m,
    // world from 30 m) is moved to each generated frame's time with a depth
    // test, and shown where its surface and the chosen vector's disagree
    // (depth engine mk2, M3; research, off by default).
    bool depth_splat{false};
    // Quad views: how each eye is composed from its views, for the flow
    // merge and the focus views' motion limit; null on the canvas path. Not
    // owned: the caller keeps it alive for the Execute call.
    const FrameGenComposition* composition{nullptr};
    // With analyze_only: the real frames each view's ring keeps
    // (FrameGenHistoryRing); 0 for the default of the path.
    std::uint8_t history_ring{0};
    // Engine motion vectors: from kCapture the backend keeps each view's
    // raw vector fields (kEngineRaw), made when the view is set up.
    FrameGenEngineMode engine_mode{FrameGenEngineMode::kOff};
    // Set by backends from kObserve: the convention the vectors' evidence is
    // taken with (FrameGenEngineValidator's, under test or locked), and
    // whether it is locked.
    FrameGenEngineConvention engine;
    bool engine_locked{false};
    // The flow ends at the optical flow hardware's level even where block
    // matching measures it (FrameGenFinalFlowLevel): from kAssist, a choice
    // between the game's vectors and measured flow never changes the level.
    bool hardware_level{false};
    // Stage 4, set by backends (VECTORXR_FRAMEGEN_ENGINE_DELTA=1, once their
    // calibration locked): world motion is worked out from the application's
    // movement where a request has it (FrameGenViewRequest::app_delta:
    // kWorldSet, FrameGenEngineWorldParams with the rotation's `delta_sign`
    // and the translation's `delta_scale`) instead of fitted to the measured
    // flow. With world_sky (VECTORXR_FRAMEGEN_ENGINE_SKY=1) extrapolating
    // filters turn the sky with that rotation (kFrameGenFlagWorldSky). On
    // the watchdog's frames (`delta_watchdog`, kFrameGenWorldDeltaWatchdog)
    // the fit runs as well, before kWorldSet, for the backend to read back:
    // the filters still read the application's movement.
    bool world_delta{false};
    int delta_sign{1};
    float delta_scale{1.0f};
    bool world_sky{false};
    bool delta_watchdog{false};
    // Stage 5, from kAssist (research, the presenter's switches): the filters
    // treat cells the game's vectors moved by their label's class instead of
    // their distance (VECTORXR_FRAMEGEN_ENGINE_FILTER=1, kFrameGenFlagEngine:
    // the head's, rigid; their own movement, kept beyond 4 m and never the
    // world's; the world's, as world content); near content of its own
    // movement (levers, a yoke) keeps it when extrapolating where it matches
    // clearly (VECTORXR_FRAMEGEN_ENGINE_COCKPIT=1); and the confidence view
    // tints the generated frames by the labels (VECTORXR_FRAMEGEN_ENGINE_TINT=1,
    // without depth_splat, whose motion map synthesis reads there).
    bool engine_filter{false};
    bool engine_cockpit{false};
    bool engine_tint{false};
    // Stage 6, Lead (research, the presenter's switches): the measured passes
    // are recorded predicated on the frame's verdict, for frames whose verdict
    // holds the vectors back; with engine_predicate false
    // (VECTORXR_FRAMEGEN_ENGINE_PREDICATE=0) none are, and kEngineMerge
    // searches every cell the vectors do not move (all of a frame whose
    // verdict holds them back). Interpolating goes as far as Lead only with
    // engine_interpolate (VECTORXR_FRAMEGEN_ENGINE_INTERPOLATE=lead).
    bool engine_predicate{true};
    bool engine_interpolate{false};
    // Stage 7, extrapolated frames of real frames whose cells were labelled
    // (research, the presenter's switches): the engine motion map
    // (VECTORXR_FRAMEGEN_ENGINE_MAP); just in time, a frame within
    // kFrameGenEngineMapReuse of the time the real frame's map was last built
    // for reads it again, scaled (VECTORXR_FRAMEGEN_ENGINE_MAP_REUSE=1); and
    // how far past the newest frame such frames may go, in real frame
    // intervals (VECTORXR_FRAMEGEN_ENGINE_REACH, 1 to kFrameGenEngineReachMost):
    // the head's and the world's motion go that far, the measured flow and
    // content's own motion one interval at most.
    FrameGenEngineMap engine_map{FrameGenEngineMap::kOff};
    bool engine_map_reuse{false};
    float engine_reach{1.0f};
    // Stage 8, interpolating (research, the presenter's switch): each cell's
    // label says whether the previous frame saw the content the game's vector
    // taken there moves (kEngineConvert's seen test, against the previous
    // frame's depth), and kEngineMerge takes such a vector without matching
    // it (FrameGenEngineVisibility); with engine_visibility_synthesis, at a
    // motion boundary synthesis shows content the previous frame did not see
    // from the newest frame alone (VECTORXR_FRAMEGEN_ENGINE_VISIBILITY=1 sets
    // both, =merge the first alone).
    bool engine_visibility{false};
    bool engine_visibility_synthesis{false};
    // Stage 8, research (VECTORXR_FRAMEGEN_ENGINE_BIDIR=1): interpolated frames
    // with depth, of a real frame whose analysis merged the game's vectors
    // in, read content being covered from the previous frame where the
    // forward map puts it (kFrameGenEngineMapForward, built per frame), in
    // place of the labels' read (input 5).
    bool engine_bidir{false};
};

struct FrameGenViewPlan {
    FrameGenExtent extent;
    std::array<FrameGenExtent, kFrameGenPyramidLevels + 1> levels{}; // [0] = full resolution
    std::uint8_t final_flow_level{3};
    bool synthesize{false};
    // Each generated frame has its own eye-shift map, built into the one
    // map texture right before it: the frames are written one at a time in
    // plan order, not drawn together at the end.
    bool frames_in_order{false};
    std::vector<FrameGenDispatch> dispatches;
};

// Slots of per-real-frame textures (history, filtered flow, depth, trust)
// at most (see FrameGenHistoryRing).
inline constexpr std::uint8_t kFrameGenHistoryRingMax = 5;

// The slots of a view's ring. Two let the newest real frame be generated
// from while the next is captured. Just in time, frames are written from a
// real frame (moved, from its previous images too) while newer ones are
// captured, a slot each: a ring of n moves a real frame until n - 1 newer
// ones were captured (shows it until n). Quad views
// (FrameGenTuning::composition) keep five, as their lead at the game's own
// rate spans a few real frames, and theirs are smaller. A canvas keeps three
// by default (its images are large); the presenter gives it five where video
// memory allows (FrameGenTuning::history_ring): a game at 30 fps keeps a real
// frame in use for 80-130 ms after its capture (Interpolate, and Extrapolate
// at its slowest), three captures and more (MSFS 2024, 2026-10-09: up to
// 308 refreshes in 30 s found the frame they needed replaced). A moved real
// frame survives n - 2 newer captures (n - 1 for Interpolate's analysis), so
// a ring holds a lead of S + ceil((w - delta) / P) refreshes, never less than
// FrameGenRingLeadFloor's: S the refreshes from the frame's release to that
// of the newer frame whose capture replaces its previous images, w that
// capture's time after its release, delta how far past its refresh's due
// point the frame's last moved refresh is written, P the refresh period.
constexpr std::uint8_t FrameGenHistoryRing(bool composed) { return composed ? 5 : 3; }
// The lead (refreshes) a ring of `ring` slots holds whenever the game's frames
// are captured, at `cadence` refreshes per real frame (1 for Dynamic):
// (ring - 2) cadences extrapolating, (ring - 1) interpolating; 1 for a ring
// shorter than three.
constexpr std::uint32_t FrameGenRingLeadFloor(std::uint8_t ring, bool interpolate, std::uint32_t cadence) {
    return ring < 3 ? 1u : static_cast<std::uint32_t>(ring - (interpolate ? 1 : 2)) * cadence;
}
inline constexpr std::uint8_t kFrameGenCanvasRingRoomy = 5;
// The ring a submission with `tuning` uses (two unless just in time).
inline std::uint8_t FrameGenHistoryRing(const FrameGenTuning& tuning) {
    if (!tuning.analyze_only) return 2;
    if (tuning.history_ring) {
        return tuning.history_ring < 2 ? std::uint8_t{2}
               : tuning.history_ring > kFrameGenHistoryRingMax ? kFrameGenHistoryRingMax
                                                               : tuning.history_ring;
    }
    return FrameGenHistoryRing(tuning.composition != nullptr);
}
static_assert(FrameGenHistoryRing(true) <= kFrameGenHistoryRingMax &&
              FrameGenHistoryRing(false) <= kFrameGenHistoryRingMax &&
              kFrameGenCanvasRingRoomy <= kFrameGenHistoryRingMax);

// Per-view ring bookkeeping shared by every backend. Slots hold the history
// color copy and the filtered flow that seeds the next search; Newest() is
// the slot the next capture writes and the next Execute generates from,
// Previous() the one the Execute before used.
class FrameGenHistoryState {
  public:
    enum Change : unsigned {
        kNone = 0,
        kAll = 1,      // extent, source format, output kind or ring size changed: recreate every texture
        kFiltered = 2, // flow quality changed: recreate the filtered flow pair
    };

    unsigned Configure(FrameGenExtent extent, std::int64_t source_format, FrameGenOutputKind output,
                       std::uint8_t final_level, std::uint8_t ring = 2);
    // True when Configure with these arguments would change nothing.
    bool Matches(FrameGenExtent extent, std::int64_t source_format, FrameGenOutputKind output,
                 std::uint8_t final_level) const;
    // True when Configure would keep the history images (the flow level
    // may still change).
    bool MatchesImages(FrameGenExtent extent, std::int64_t source_format, FrameGenOutputKind output) const;
    FrameGenViewRequest Effective(const FrameGenViewRequest& request) const;
    // `trusted`: the newest trust scores were written (kTrustUpdate ran).
    void Commit(bool synthesized, bool trusted = false);
    // The flow textures may be rebuilt at the same level if a partial
    // ring resize has to fall back to a full replacement.
    void InvalidateFlow() { filtered_valid_ = {}; }
    void Invalidate();

    std::uint8_t Newest() const { return newest_; }
    std::uint8_t Previous() const { return static_cast<std::uint8_t>((newest_ + ring_ - 1u) % ring_); }
    std::uint8_t Ring() const { return ring_; }
    FrameGenExtent Extent() const { return extent_; }

  private:
    FrameGenExtent extent_{};
    std::int64_t source_format_{0};
    FrameGenOutputKind output_{FrameGenOutputKind::kSrgb8};
    std::uint8_t final_level_{0};
    std::uint8_t ring_{2};
    std::uint8_t newest_{0};
    std::array<bool, kFrameGenHistoryRingMax> history_valid_{};
    std::array<bool, kFrameGenHistoryRingMax> filtered_valid_{};
    std::array<bool, kFrameGenHistoryRingMax> trust_valid_{};
};

std::uint8_t FrameGenFinalFlowLevel(FrameGenFlowQuality quality);
// The level the plan's flow ends at: the quality's, or the hardware's (with
// hardware_flow or hardware_level).
std::uint8_t FrameGenFinalFlowLevel(const FrameGenTuning& tuning);

// How an application's depth swapchain encodes view depth
// (XrCompositionLayerDepthInfoKHR): minDepth..maxDepth spans nearZ..farZ in
// meters with 1/z linear; nearZ > farZ is reversed depth; either may be
// infinite.
struct FrameGenDepthEncoding {
    float min_depth{0.0f};
    float max_depth{1.0f};
    float near_z{0.1f};
    float far_z{1000.0f};
    // Decoded depth is multiplied by this (FrameGenDepthValidator::Scale):
    // games describe their near plane wrongly too.
    float scale{1.0f};
};

// Whether two depth descriptions are the same (minDepth, maxDepth, nearZ and
// farZ; the scale is not the game's).
inline bool SameFrameGenDepthDescription(const FrameGenDepthEncoding& a, const FrameGenDepthEncoding& b) {
    return a.min_depth == b.min_depth && a.max_depth == b.max_depth && a.near_z == b.near_z && a.far_z == b.far_z;
}

// Linear depth at or beyond this many meters is infinitely far (FG_FAR_DEPTH).
inline constexpr float kFrameGenFarDepth = 100000.0f;

// A texel's vector (xy) as `encoding` decodes it, from the image's raw rgba.
std::array<float, 2> DecodeFrameGenMotion(const FrameGenMotionEncoding& encoding, const std::array<float, 4>& raw);

// kEngineCapture: a raw vector not finite, or longer than kFrameGenEngineRawLimit
// on either axis in its own units (eight image widths in NDC, sixteen in uv;
// vectors in pixels would need a larger limit), is stored as this on both
// axes (half float's largest); an exact zero stays zero.
inline constexpr float kFrameGenEngineInvalid = 65504.0f;
inline constexpr float kFrameGenEngineRawLimit = 16.0f;
// The raw fields each view keeps (VECTORXR_FRAMEGEN_ENGINE_RAW_SLOTS=3: one
// more, so a capture waits for an older Execute).
inline constexpr std::size_t kFrameGenEngineRawSlots = 3;

// The kEngineCapture dispatch for the eyes of one half-resolution extent
// `l1` (`views` of them, 1 or 2): each eye's motion vector region
// (`rect0`, `rect1`: x, y, width, height in the image's texels, at array
// slice `slice0`, `slice1`) resampled to the grid by kDepth's nearest rule.
// size = (l1, rect0's extent), fov_current = (rect0's offset, rect1's
// offset), fov_previous = (rect1's extent, slice0, slice1), options.x =
// views. The backend dispatches `views` deep: id.z picks the eye.
FrameGenDispatch BuildFrameGenMotionCaptureDispatch(FrameGenExtent l1, const std::array<std::int32_t, 4>& rect0,
                                                    const std::array<std::int32_t, 4>& rect1, std::uint32_t slice0,
                                                    std::uint32_t slice1, std::uint32_t views);

// The kDepth dispatch for one view: resamples the region `depth_rect` (in
// depth texels, array slice `array_index`) of the application's depth image
// to the view's half-resolution grid as linear view depth.
FrameGenDispatch BuildFrameGenDepthDispatch(FrameGenExtent view_extent, std::int32_t rect_x, std::int32_t rect_y,
                                            std::uint32_t rect_width, std::uint32_t rect_height,
                                            std::uint32_t array_index, const FrameGenDepthEncoding& encoding);

// Games do not always describe their depth correctly (reversed depth marked
// as standard is common, transparent cockpit glass is written to depth), and
// wrong depth makes head-movement compensation distort the image. Depth is
// therefore checked against the other eye: view 0 is warped into view 1 by
// its depth and the eyes' relative pose, which only lines up where the depth
// is read correctly. The kDepthCheck pass scores two readings of view 0's
// captured depth (as decoded, near and far swapped) against no depth,
// writing kFrameGenDepthCheckTexels texels per cell of a
// kFrameGenDepthCheckCells grid: a FrameGenDepthScore per reading, then the
// samples both eyes see.
inline constexpr std::uint32_t kFrameGenDepthCheckCells = 32;
inline constexpr std::uint32_t kFrameGenDepthCheckSamples = 4; // per cell side
inline constexpr std::uint32_t kFrameGenDepthCheckTexels = 5;  // per cell, side by side
// Scale probes per check: the depth scaled by exp(step * (j - 2)).
inline constexpr std::size_t kFrameGenDepthScaleProbes = 5;
// Cells of a check where an eye's depth varies (FrameGenDepthEvidence::
// source_varied) needed to swap or scale depth, or identify a filled eye
// against a clear one. Sparse foreground can still justify the decoded
// reading below this threshold; exactly uniform depth has none and is never
// taken up. The validator judges batches of kFrameGenDepthBatchChecks.
inline constexpr double kFrameGenDepthVariedCells = 16.0;
inline constexpr std::uint32_t kFrameGenDepthBatchChecks = 3;
// `scale` is the scale the checked depth was decoded with, `probe_step`
// the probes' step (natural log).
FrameGenDispatch BuildFrameGenDepthCheckDispatch(const FrameGenViewGeometry& view0, const FrameGenViewGeometry& view1,
                                                 const FrameGenDepthEncoding& encoding, float scale = 1.0f,
                                                 float probe_step = 0.08f);

// The kDepthTrust dispatch for one view of a stereo pair: compares each
// texel of `own`'s linear depth with what `other` sees and writes the
// evidence (positive confirms the depth, negative says the content is
// infinitely far) into the view's newest trust texture, from which
// kTrustUpdate scores the texel.
FrameGenDispatch BuildFrameGenDepthTrustDispatch(FrameGenExtent view_extent, const FrameGenViewGeometry& own,
                                                 const FrameGenViewGeometry& other);
// The kDepthScale dispatch for the same view pair, recorded right after
// kDepthTrust: per trust tile, the other eye's error at each probed scale
// of the depth (see FG_PASS_DEPTH_SCALE).
FrameGenDispatch BuildFrameGenDepthScaleDispatch(FrameGenExtent view_extent, const FrameGenViewGeometry& own,
                                                 const FrameGenViewGeometry& other);

enum class FrameGenDepthReading : std::uint8_t {
    kUnknown,     // not checked yet: depth is not used
    kAsSubmitted, // the game's description is right
    kReversed,    // near and far swapped (reversed depth described as standard, or the reverse)
    kUnusable,    // no reading lines the eyes up better than no depth, or the other eye mostly disproves it
};

const char* ToString(FrameGenDepthReading reading);

// One reading's evidence from kDepthCheck, over the samples both eyes see
// where the reading moves content by more than a texel compared with no
// depth.
struct FrameGenDepthScore {
    double error{0.0};    // luma error, per sample "infinitely far" instead where that is clearly better
    double none{0.0};     // luma error of the same samples without depth
    double samples{0.0};
    double fallback{0.0}; // samples where the other eye disproved the reading
    // Below 1 where the reading lines the eyes up better than no depth.
    double Ratio() const { return none > 0.0 ? error / none : 1.0; }
};

struct FrameGenDepthEvidence {
    FrameGenDepthScore decoded; // as currently decoded
    FrameGenDepthScore swapped; // near and far swapped
    double binocular{0.0};      // samples both eyes see
    // The other eye's error with the depth scaled by each probe's factor,
    // summed over `probed` samples (cockpit-near, moved and lined up better
    // than without depth).
    std::array<double, kFrameGenDepthScaleProbes> probes{};
    double probed{0.0};
    double cockpit{0.0};        // ... whose depth is nearer than 10 m (none: empty depth)
    // Check cells (of kFrameGenDepthCheckCells squared) where the checked
    // eye's depth, and the other eye's, differs from its depth at the view's
    // centre: none where an eye's depth is uniform (a game that leaves it
    // clear), whatever the decoding.
    double source_varied{0.0};
    double other_varied{0.0};
    FrameGenDepthEvidence& operator+=(const FrameGenDepthEvidence& other);
};

// Decides how to read a game's depth from kDepthCheck evidence: whether to
// use it, and whether to swap its near and far. Only on evidence: depth
// exactly the same all over the checked eye is never taken up (where it
// reads as infinitely far, left clear, it decides nothing; where it moves
// content it is not usable). Sparse depth is judged as decoded; near and far
// are swapped only with broader variation, where the decoded reading moves
// content too and lines the eyes up worse. The scale also needs broader
// variation, and probes that show a clear trend.
class FrameGenDepthValidator {
  public:
    void Add(const FrameGenDepthEvidence& check);
    FrameGenDepthReading Reading() const { return reading_; }
    // Whether the depth pass should swap the game's near and far.
    bool Swapped() const { return swapped_; }
    // What decoded depth is multiplied by: found by searching the scale that
    // lines the eyes up best (the check's probes), 1 until then.
    float Scale() const { return scale_; }
    // The probes' step (natural log): wide while searching, narrowing as
    // the scale settles.
    float ProbeStep() const { return probe_step_; }
    // Changes whenever the decoding does (Swapped, Scale): depth captured
    // with an older decoding is not used.
    std::uint32_t Generation() const { return generation_; }
    // Changes with the decoding and with the probes' step: checks recorded
    // with either older are not added.
    std::uint32_t CheckGeneration() const { return check_generation_; }
    bool Usable() const { return reading_ == FrameGenDepthReading::kAsSubmitted || reading_ == FrameGenDepthReading::kReversed; }
    // Checks run every submission until a decision holds, then three in a
    // row every 20 submissions.
    bool WantsCheck(std::uint64_t submission) const;
    // Counts decisions that changed something, so callers can log each once.
    std::uint32_t Decisions() const { return decisions_; }
    // Counts the evidence batches judged (three checks each), changed or not.
    std::uint32_t Batches() const { return batches_; }
    // The evidence behind the last decision.
    const FrameGenDepthEvidence& Evidence() const { return evidence_; }
    // Forgets every reading, as for a new game; the generations keep
    // counting, so depth decoded or checked before is never taken as new.
    void Restart();
    // Tests and replays: this reading, swap and scale from now on, whatever
    // the evidence says (checks are still counted): what depth does once
    // taken up, apart from deciding whether to take it up.
    void LockForTest(FrameGenDepthReading reading, bool swapped, float scale);

  private:
    bool locked_{false}; // LockForTest
    std::uint32_t batches_{0};
    FrameGenDepthEvidence sums_;
    std::uint32_t checks_{0};
    FrameGenDepthReading reading_{FrameGenDepthReading::kUnknown};
    bool swapped_{false};
    float scale_{1.0f};
    float probe_step_{0.08f};
    bool settled_{false};
    std::uint32_t generation_{0};
    std::uint32_t check_generation_{0};
    std::uint32_t decisions_{0};
    FrameGenDepthEvidence evidence_;
    // Dropped for being mostly disproved: passing batches in a row still
    // needed before a reading is taken up again (FrameGenDepthValidator::Add).
    static constexpr std::uint32_t kDisprovedWait = 2;
    std::uint32_t disproved_wait_{0};
};

// Which eye's depth the check reads, and whether an eye takes the other's.
// Star Citizen describes depth for both eyes but fills only the right eye's
// (the left stays clear): its left depth is uniform while the right eye's
// varies. Six checks in a row that find one eye's depth uniform and the
// other eye's not decide it for the session, whichever eye is empty: the
// check then reads the eye with depth, and the empty eye takes that eye's
// depth moved to its view (kDepthCrossSplat/kDepthCrossResolve).
class FrameGenDepthEyes {
  public:
    // A check's evidence (one check, not a batch), made from view `source`'s
    // depth. True when it decided the source eye is empty: the depth
    // validator judged that eye's depth until now and must start over (an
    // empty other eye changes nothing the validator judged).
    bool Add(std::size_t source, const FrameGenDepthEvidence& check);
    std::size_t Source() const { return source_; }
    // The eye that takes the other's depth, once decided.
    std::optional<std::size_t> Empty() const { return empty_; }

  private:
    std::size_t source_{0};
    std::optional<std::size_t> empty_;
    std::uint32_t source_streak_{0}; // checks in a row finding the checked eye's depth clear
    std::uint32_t other_streak_{0};  // ... the other eye's
};

struct FrameGenDepthStatus {
    FrameGenDepthReading reading{FrameGenDepthReading::kUnknown};
    std::uint32_t decisions{0};
    FrameGenDepthEvidence evidence;
    float scale{1.0f};
    // For the depth check's Debug line (one per batch).
    std::uint32_t batches{0};
    bool swapped{false};
    float probe_step{0.0f};
    // FrameGenDepthEyes: the eye given the other eye's depth, -1 for none.
    int empty_view{-1};
};

// The kDepthCrossSplat (mode 0: clear the keys on the target eye's grid; 1:
// splat the source eye's depth) or kDepthCrossResolve dispatch moving one
// eye's half-resolution linear depth to the other eye's view.
FrameGenDispatch BuildFrameGenDepthCrossDispatch(FrameGenPass pass, std::uint32_t mode, FrameGenExtent source_extent,
                                                 FrameGenExtent target_extent, const FrameGenViewGeometry& source,
                                                 const FrameGenViewGeometry& target);
// The kFlowPackRaw dispatch for a view of this extent (half resolution).
FrameGenDispatch BuildFrameGenRawPackDispatch(FrameGenExtent view_extent);

// Research (FrameGenViewRequest::implicit_near): the extents of the stereo
// sweep's cost atlas for a view's kFrameGenImplicitStereoLevel extent and of
// the parallax sweep's for its kFrameGenImplicitLevel extent.
inline FrameGenExtent FrameGenImplicitStereoAtlas(FrameGenExtent level) {
    return {level.width * kFrameGenImplicitStereoColumns, level.height * kFrameGenImplicitStereoRows};
}
inline FrameGenExtent FrameGenImplicitParallaxAtlas(FrameGenExtent level) {
    return {level.width * kFrameGenImplicitParallaxColumns, level.height * kFrameGenImplicitParallaxRows};
}
// The stereo sweep's step in inverse depth (per meter) for a view and its
// partner: one pixel of disparity at the middle of the partner's image at
// `partner_level` (its kFrameGenImplicitStereoLevel extent). 0 for a pair
// without a baseline.
float FrameGenImplicitStereoStep(const FrameGenViewGeometry& view, const FrameGenViewGeometry& partner,
                                 FrameGenExtent partner_level);
// The parallax sweep between a view's newest and previous pose on a grid of
// `level` (its kFrameGenImplicitLevel extent): inverse depths from 0 to 4 per
// meter along the line the head's translation moves content fixed in the
// application's space, `far_count` of them `far_step` apart from 0 up to
// 1/4 m (far content), then `near_count` from `near_start` (1/4 m) on,
// `near_step` apart: half a pixel of the level apart or less, reaching 20
// pixels at most and kFrameGenImplicitParallaxHypotheses in all (a longer
// reach is stepped more coarsely). None (near_count 0) where the head's
// translation moves near content less than a pixel of the level against far
// content: nothing tells them apart then.
// Whether the head moved so little between a view's two poses that content
// kFrameGenImplicitCockpit meters away shifted less than
// kFrameGenImplicitStillPixels of the view (`extent`) by its translation:
// cockpit content is then as good as still without depth too.
bool FrameGenImplicitStill(const FrameGenViewGeometry& newest, const FrameGenViewGeometry& previous,
                           FrameGenExtent extent);
struct FrameGenImplicitSweep {
    std::uint32_t far_count{0};
    std::uint32_t near_count{0};
    float far_step{0.0f};
    float near_start{0.25f};
    float near_step{0.0f};
};
FrameGenImplicitSweep FrameGenImplicitParallaxSweep(const FrameGenViewGeometry& newest,
                                                    const FrameGenViewGeometry& previous, FrameGenExtent level);

// Luma level a flow level matches against: two levels finer, at most half resolution.
std::uint8_t FrameGenMatchLevel(std::uint8_t flow_level);
std::array<FrameGenExtent, kFrameGenPyramidLevels + 1> FrameGenPyramid(FrameGenExtent extent);
FrameGenViewPlan BuildFrameGenViewPlan(const FrameGenViewRequest& request, const FrameGenTuning& tuning);

// Just-in-time synthesis: one generated frame of a view from a real frame
// an analyze_only plan measured (`request` as that plan was built from, its
// shift the eye's movement per unit forward in time, as when extrapolating),
// at `fraction` (FrameGenTuning::fractions) in `mode`: its eye-shift map
// when the eye moves, then the frame into output 0. Extrapolating from a
// frame analyzed for interpolation reads the cover flow (kFilteredCover). A
// frame at the newest frame's own time, or without motion measured, is the
// newest frame unchanged. `stale_flow` (extrapolating): the frame's own
// motion is not measured yet, so the previous real frame's flow moves it
// (kFilteredPrevious, read where the content was in that frame); nothing
// of its own analysis is read (no depth, so no eye shift: one refresh's head
// movement is a fraction of a millimetre).
// Stage 7: extrapolating a real frame whose cells were labelled, with
// FrameGenTuning::engine_map, the engine motion map is built for the frame
// (merged: in place of the eye-shift map), and `fraction` may go up to
// FrameGenTuning::engine_reach; with `map_time` (FrameGenTuning::
// engine_map_reuse), the map built for this real frame at that time is read
// again, scaled to this frame's, and none is built.
FrameGenViewPlan BuildFrameGenSynthesisPlan(const FrameGenViewRequest& request, const FrameGenTuning& tuning,
                                            FrameGenSynthesisMode mode, float fraction, bool cover_flow,
                                            bool stale_flow = false, float map_time = 0.0f);
// The time (FrameGenTuning::fractions' units) of the engine motion map a
// synthesis plan builds (stage 7); none when it builds none.
std::optional<float> FrameGenEngineMapTime(const FrameGenViewPlan& plan);
// Whether a frame at `time` may read the engine motion map built for its real
// frame at `map_time` again, scaled (FrameGenTuning::engine_map_reuse): within
// kFrameGenEngineMapReuse of it, both within one interval. Past it a map's
// flow stops at one interval while its models go on, which no one scale keeps.
bool FrameGenEngineMapReusable(float time, float map_time);

// Interpolation fraction or extrapolation distance for a generated frame
// displayed at target_time, given the two real frames' display times. Clamped
// so a hitch never pushes content past the real frames' motion: one interval,
// or extrapolating `reach` of them (stage 7, FrameGenTuning::engine_reach).
float FrameGenFraction(FrameGenSynthesisMode mode, std::int64_t previous_time, std::int64_t newest_time,
                       std::int64_t target_time, float reach = 1.0f);

// Over-prediction dampening (frameGeneration.predictionDampening). Frame
// Generation tells the game a display time later than the runtime's own
// wait would (`app_time` against `native_time`): the lead its frames need to
// be shown on time. The head is located for a time between the two instead:
// `strength` (0 to 1) of that lead taken back, 1 the runtime's own time. The
// time the game is told, ends its frame with and its frame is shown at stay
// as they are. Never before `native_time`, never after `app_time`.
std::int64_t FrameGenPoseTime(std::int64_t app_time, std::int64_t native_time, double strength);
// The strength a frame is given: the last frame's moved toward `target` by
// at most `step` (5 points a frame), so engaging, standing down and a
// setting changed never step the head.
inline constexpr double kFrameGenDampeningStep = 0.05;
double FrameGenDampeningSlew(double current, double target, double step = kFrameGenDampeningStep);

// Whether a time a game asks a pose for belongs to the frame told `app_time`
// without being that time: from the time told up to one of the frame's
// reported periods on (MSFS 2024 locates its views one reported period after
// the display time it was told, every frame: the one case seen that needs
// it), with a quarter of a period either side for a time a game rounds or
// offsets a little. Nothing wider: a head asked "now" lies one or more
// frames before the time told, and a time two periods on is another frame's;
// neither is this frame's pose, and moving them would turn unrelated
// queries (the window was two periods either way, 44 ms at 2x on 90 Hz).
bool FrameGenPoseTimeNear(std::int64_t time, std::int64_t app_time, std::int64_t reported_period);

// The newest frames' pose times by the display time each was told
// (FrameGenPresenter::PoseTimeFor). A time told exactly answers that frame's
// pose time, every time it is asked; one near a frame told
// (FrameGenPoseTimeNear; the nearest such frame) is moved back as far as
// that frame was; any other time is answered as it is. Not thread-safe.
class FrameGenPoseTimes {
  public:
    static constexpr std::size_t kKept = 8;
    void Add(std::int64_t app_time, std::int64_t pose_time, std::int64_t reported_period);
    void Clear();
    std::int64_t For(std::int64_t time) const;
    // Some frame kept is located at another time than it was told.
    bool Shifts() const;
    std::size_t Size() const { return count_; }

  private:
    struct Entry {
        std::int64_t app_time{0};
        std::int64_t pose_time{0};
        std::int64_t reported_period{0};
    };
    std::array<Entry, kKept> entries_{};
    std::size_t count_{0};
    std::size_t next_{0};
};

// How far the pose a real frame was rendered with is from where the head
// was when the frame was shown (FrameGenPresenter's pose probe): the first
// eye as the game submitted it against the runtime's answer for the frame's
// true display time, asked right before it is shown.
struct FrameGenHeadPose {
    std::array<double, 3> position{0.0, 0.0, 0.0};         // meters
    std::array<double, 4> orientation{0.0, 0.0, 0.0, 1.0}; // x, y, z, w
};
struct FrameGenPredictionError {
    double degrees{0.0};     // the turn between the two
    double millimeters{0.0}; // the distance between the two
    // The part along the head's own motion (its turn and its movement since
    // the real frame before, as the runtime located them): positive, the
    // game rendered past where the head went (overshoot); negative, behind
    // it. None while the head is still (and has been for kHeadingHeld).
    std::optional<double> ahead_degrees;
    std::optional<double> ahead_millimeters;
    // How much the error changed since the real frame before: what shows as
    // a wobble. None after a break.
    std::optional<double> jitter_degrees;
    std::optional<double> jitter_millimeters;
};
struct FrameGenPredictionPercentiles {
    std::uint64_t count{0};
    double p50{0.0};
    double p95{0.0};
};
class FrameGenPredictionMeter {
  public:
    // The head counts as moving above these; its last direction is kept this
    // long after (a stop's overshoot shows once the head is already still).
    static constexpr double kTurning = 2.0;                   // degrees per second
    static constexpr double kMoving = 0.02;                   // meters per second
    static constexpr std::int64_t kHeadingHeld = 200'000'000; // ns
    static constexpr std::size_t kMostSamples = 4096;         // a window's

    // A real frame shown at `time` (ns). `continuous`: it follows the frame
    // added before it directly, in the same space.
    FrameGenPredictionError Add(std::int64_t time, const FrameGenHeadPose& rendered, const FrameGenHeadPose& located,
                                bool continuous);
    void Break();     // the next frame follows nothing
    void NewWindow(); // the summary's window begins again; the motion is kept
    std::uint64_t Frames() const { return frames_; }
    FrameGenPredictionPercentiles Degrees() const;
    FrameGenPredictionPercentiles Millimeters() const;
    FrameGenPredictionPercentiles AheadDegrees() const;
    FrameGenPredictionPercentiles AheadMillimeters() const;
    FrameGenPredictionPercentiles JitterDegrees() const;
    FrameGenPredictionPercentiles JitterMillimeters() const;
    // ", poseAheadDeg=p50/p95, poseAheadMm=..., poseErrDeg=..., poseErrMm=...,
    // poseJitterDeg=..., poseJitterMm=..., poseFrames=n" ("-": no sample).
    std::string Text() const;

  private:
    struct Last {
        std::int64_t time{0};
        FrameGenHeadPose located;
        std::array<double, 3> turn{};   // rendered against located, degrees (a rotation vector)
        std::array<double, 3> offset{}; // millimeters
    };
    std::optional<Last> last_;
    std::optional<std::array<double, 3>> turn_heading_; // unit: the head's turn
    std::int64_t turn_heading_time_{0};
    std::optional<std::array<double, 3>> move_heading_; // unit: the head's movement
    std::int64_t move_heading_time_{0};
    std::uint64_t frames_{0};
    std::vector<double> degrees_;
    std::vector<double> millimeters_;
    std::vector<double> ahead_degrees_;
    std::vector<double> ahead_millimeters_;
    std::vector<double> jitter_degrees_;
    std::vector<double> jitter_millimeters_;
};

// Row-major rotation taking newest-view directions into previous-view space.
std::array<std::array<float, 3>, 3> FrameGenRelativeRotation(const std::array<float, 4>& newest,
                                                             const std::array<float, 4>& previous);

// The shaders' mapping between two views (MapToPrevious and MapToNewest in
// framegen.hlsl) on the CPU: both views' tangents and the relative pose the
// plan's constants carry (with depth, the newest view's position in the
// previous view's space too).
struct FrameGenViewMapping {
    std::array<float, 4> fov_current{};
    std::array<float, 4> fov_previous{};
    std::array<std::array<float, 3>, 3> rotation{}; // newest-view direction -> previous-view direction
    std::array<float, 3> translation{};
    bool depth{false};
};
FrameGenViewMapping BuildFrameGenViewMapping(const FrameGenViewGeometry& newest, const FrameGenViewGeometry& previous,
                                             bool depth);
// Where newest-view `uv` (content at linear depth `depth`, rotation only
// without it) lies in the previous view; false behind it or outside its
// image (`previous_uv` is still set outside it).
bool FrameGenMapToPrevious(const FrameGenViewMapping& mapping, const std::array<float, 2>& uv, float depth,
                           std::array<float, 2>& previous_uv);
// Its inverse, for content at newest-view depth `depth`; false behind the
// newest view.
bool FrameGenMapToNewest(const FrameGenViewMapping& mapping, const std::array<float, 2>& previous_uv, float depth,
                         std::array<float, 2>& newest_uv);

// --- Engine motion vectors: which image a frame's vectors are in -----------

// Images of a motion vector swapchain the census reads (runtimes make three).
inline constexpr std::uint32_t kFrameGenEngineImages = 3;

// One frame's census of a view's motion vector images (kEngineCensus), as
// the image tracker reads it.
struct FrameGenEngineTrackerFrame {
    std::uint64_t frame{0}; // frames that carried a projection layer, counted by the layer
    // The head moved more than 0.3 degrees or 2 mm since the frame before, or
    // the application's space more than 5 cm (appSpaceDeltaPose): its vectors
    // must differ from the frame before's. Other frames show nothing.
    bool informative{false};
    std::uint64_t handle{0};             // the motion vector swapchain
    std::array<std::int32_t, 4> rect{}; // its region: x, y, width, height
    std::uint32_t images{0};             // up to kFrameGenEngineImages
    std::array<std::uint64_t, kFrameGenEngineImages> hashes{};
    // The images the census read (bits; the others' hashes mean nothing):
    // in production the image the frame's vectors are thought to be in,
    // and every image now and then.
    std::uint32_t censused{~0u};
    // The images the frame's color and depth swapchains released for it.
    std::uint32_t color_index{0};
    std::uint32_t depth_index{0};
    // A game following the specification released a motion vector image for
    // the frame: that one.
    std::optional<std::uint32_t> released;
};

// Which of a game's motion vector images a frame's vectors are in. MSFS 2024
// never acquires, waits on or releases them, so the census says: per
// informative frame, the images whose hash changed since their own last
// census. Frames where exactly one changed score every policy a game could
// follow over a window of 120 informative frames; one explaining 95% of 60
// such frames or more, with no policy that predicts otherwise above 60%, is
// locked. Five mispredictions while locked (in the window), another
// swapchain or another region unlock it. More than 90% of 300 informative
// frames changing nothing: the images are not written. A census of some of
// the images (FrameGenEngineTrackerFrame::censused, production's chosen
// image) only keeps their hashes: frames are scored from censuses of every
// image, each compared with that image's own last census.
class FrameGenEngineImageTracker {
  public:
    enum class Policy : std::uint8_t {
        kNone,          // nothing known yet
        kReleased,      // the image the swapchain released (the specification's way)
        kConstant,      // always image `parameter`
        kCycle,         // (frame + parameter) % images
        kColor,         // the image index the color swapchain released
        kDepth,         // ... the depth swapchain released
        kColorNext,     // the color index + 1
        kColorPrevious, // the color index - 1
        kAll,           // every image is written alike: any of them
        kUnwritten,     // none is
    };
    struct Hypothesis {
        Policy policy{Policy::kNone};
        std::uint32_t parameter{0};
        double share{0.0}; // of the single-change frames in the window it explains
    };

    void Add(const FrameGenEngineTrackerFrame& frame);
    // The image a frame's vectors are in: the locked policy's, else the best
    // guess (the color index while nothing explains more); none while the
    // images are not written.
    std::optional<std::uint32_t> Image(std::uint64_t frame, std::uint32_t color_index, std::uint32_t depth_index,
                                       std::optional<std::uint32_t> released) const;
    bool Locked() const { return locked_; }
    bool NotWritten() const;
    // The policy explaining the most single-change frames in the window, and
    // the best of those predicting otherwise on at least one of them (equal
    // predictions are one policy: a color swapchain cycling with the frames
    // follows both).
    Hypothesis Best() const;
    Hypothesis RunnerUp() const;
    // In the window: informative frames, and those where one image changed,
    // every image alike, more than one (not alike) or none.
    std::uint32_t WindowFrames() const { return static_cast<std::uint32_t>(window_.size()); }
    std::uint32_t SingleChanges() const;
    std::uint32_t AllChanged() const;
    std::uint32_t SeveralChanged() const;
    std::uint32_t NoneChanged() const;
    // Session totals.
    std::uint64_t Mispredictions() const { return mispredictions_; }
    std::uint64_t Locks() const { return locks_; }
    std::uint64_t Unlocks() const { return unlocks_; }

  private:
    enum class Change : std::uint8_t { kNone, kSingle, kAll, kSeveral };
    struct Entry {
        Change change{Change::kNone};
        std::uint32_t image{0}; // kSingle: the image that changed
        std::uint64_t frame{0};
        std::uint32_t color_index{0};
        std::uint32_t depth_index{0};
        bool mispredicted{false}; // locked, and the locked policy said otherwise
    };
    std::uint32_t Predict(const Hypothesis& hypothesis, const Entry& entry) const;
    // Every policy the images could follow, scored over the window.
    std::vector<Hypothesis> Score() const;
    void Restart();

    std::uint64_t handle_{0};
    std::array<std::int32_t, 4> rect_{};
    std::uint32_t images_{0};
    std::array<std::optional<std::uint64_t>, kFrameGenEngineImages> hashes_{};
    std::deque<Entry> window_;            // the last 120 informative frames
    std::deque<std::uint8_t> written_;    // the last 300 informative frames: 1 where an image changed
    std::uint32_t released_streak_{0};    // frames in a row the swapchain released an image
    bool locked_{false};
    Hypothesis lock_{};
    std::uint64_t mispredictions_{0};
    std::uint64_t locks_{0};
    std::uint64_t unlocks_{0};
};

const char* ToString(FrameGenEngineImageTracker::Policy policy);

// --- Engine motion vectors: calibration (stage 0 research) -----------------
//
// How a game's decoded vectors e relate to what the poses predict, in D3D
// NDC (x right, y up), the current frame minus the previous one: n = g * e
// per axis. Used by the census's online fit and by
// `depthxr_framegen_tests engine-calibrate`.

// e on one axis fitted as a * p_r + b * p_t + c: p_r the prediction from the
// head's rotation alone (depth 0), p_t what its translation adds at the
// content's depth; or as a line, e = a * (p_r + p_t) + c.
class FrameGenEngineAxisFit {
  public:
    struct Solution {
        bool valid{false};
        double a{0.0};
        double b{0.0};
        double c{0.0};
        double corr2{0.0}; // the share of e's variance the fit explains
        double samples{0.0};
    };
    void Add(double e, double rotation, double translation);
    FrameGenEngineAxisFit& operator+=(const FrameGenEngineAxisFit& other);
    // The sums as the evidence passes write them (kFrameGenEngineAxisTerms
    // floats): n, the sums of p_r, p_t and e, then of p_r^2, p_t^2,
    // p_r p_t, e p_r, e p_t and e^2.
    static FrameGenEngineAxisFit FromSums(const float* sums);
    // The sums with each e read as e / gain + offset.
    FrameGenEngineAxisFit Unscaled(double gain, double offset) const;
    Solution Solve() const;
    Solution SolveLine() const;
    // e fitted to one part alone (e = a * p_r + c, or e = b * p_t + c).
    Solution SolveRotation() const;
    Solution SolveTranslation() const;
    // The mean of e - a * p_r - b * p_t: these samples' intercept under
    // another fit's a and b (their mean e with both 0).
    double Intercept(double a, double b) const { return n_ > 0.0 ? (e_ - a * r_ - b * t_) / n_ : 0.0; }
    double Samples() const { return n_; }
    // Sum of the squared rotation part: the regression's leverage.
    double RotationSpread() const { return rr_ - (n_ > 0.0 ? r_ * r_ / n_ : 0.0); }
    double TranslationSpread() const { return tt_ - (n_ > 0.0 ? t_ * t_ / n_ : 0.0); }
    // Sums of the squares about the means: of e, and of p_r + p_t.
    double Spread() const { return ee_ - (n_ > 0.0 ? e_ * e_ / n_ : 0.0); }
    double PredictionSpread() const {
        const double p = r_ + t_;
        return rr_ + 2.0 * rt_ + tt_ - (n_ > 0.0 ? p * p / n_ : 0.0);
    }
    // Sums of e p_r and e^2 about the origin (the off-diagonal test).
    double ErrorRotation() const { return er_; }
    double ErrorSquares() const { return ee_; }
    double RotationSquares() const { return rr_; }

  private:
    double n_{0.0}, r_{0.0}, t_{0.0}, e_{0.0};
    double rr_{0.0}, tt_{0.0}, rt_{0.0}, er_{0.0}, et_{0.0}, ee_{0.0};
};

// A fit whose a gives the vectors' gain (1 / a): one explaining at least
// this share of the vectors' variance. With the head still a fit only
// follows tracking noise.
inline constexpr double kFrameGenEngineGainCorr2 = 0.5;
inline bool GivesFrameGenEngineGain(const FrameGenEngineAxisFit::Solution& fit) {
    return fit.valid && fit.a != 0.0 && fit.corr2 >= kFrameGenEngineGainCorr2;
}

// A convention's gain (n = g * e) with its name.
struct FrameGenEngineGain {
    const char* name{""};
    std::array<double, 2> gain{1.0, 1.0};
};
// The canonical gains for vectors of a region `vectors` in size and a color
// view of `color`: NDC with y up (XR_FB_space_warp's text), Vulkan NDC (y
// down, XR_EXT_frame_synthesis), uv (y down), the vectors' pixels and the
// color view's pixels (y down), and each as previous minus current.
std::vector<FrameGenEngineGain> FrameGenEngineCanonicalGains(FrameGenExtent vectors, FrameGenExtent color);
// The canonical gain nearest `gain`, and the larger of its axes' relative
// errors.
FrameGenEngineGain NearestFrameGenEngineGain(const std::array<double, 2>& gain, FrameGenExtent vectors,
                                             FrameGenExtent color, double& error);

// Where content at newest-view `uv` (linear depth `depth`: 0 or less, or
// kFrameGenFarDepth and beyond, infinitely far) was in the previous frame,
// as NDC current minus previous, for vectors leaving `camera` of the
// movement. `newest` and `previous` are the poses the game rendered with;
// content nearer than kFrameGenEngineCockpit stays in the application's
// space, content from kFrameGenEngineWorld on (and infinitely far) moved
// with it by appSpaceDeltaPose (`delta_*`; `delta_sign` -1 takes its
// rotation conjugated). False where the content was behind the view, or is
// between the two (no model).
inline constexpr float kFrameGenEngineCockpit = 4.0f;
inline constexpr float kFrameGenEngineWorld = 30.0f;
bool FrameGenEnginePrediction(const FrameGenViewGeometry& newest, const FrameGenViewGeometry& previous,
                              const std::array<float, 4>& delta_orientation, const std::array<float, 3>& delta_position,
                              int delta_sign, FrameGenEngineCamera camera, const std::array<float, 2>& uv, float depth,
                              std::array<double, 2>& prediction);

// One sample of a view's vectors: where, its content's linear depth, and
// its vector as decoded.
struct FrameGenEngineCalibrationSample {
    std::array<float, 2> uv{};
    float depth{0.0f};
    std::array<float, 2> vector{};
};

// A frame's samples, with the poses the game rendered it and the frame
// before with (and the one before that, for the lag test).
struct FrameGenEngineCalibrationFrame {
    FrameGenViewGeometry newest;
    FrameGenViewGeometry previous;
    std::optional<FrameGenViewGeometry> before_previous;
    std::array<float, 4> delta_orientation{0.0f, 0.0f, 0.0f, 1.0f};
    std::array<float, 3> delta_position{};
    FrameGenExtent vectors; // the vectors' region (pixels as units)
    FrameGenExtent color;   // the color view
    std::vector<FrameGenEngineCalibrationSample> samples;
};

// A camera model's fit over every sample with a model (cockpit and world).
struct FrameGenEngineCandidate {
    FrameGenEngineCamera camera{FrameGenEngineCamera::kIncluded};
    int delta_sign{1};
    std::array<FrameGenEngineAxisFit::Solution, 2> fit{}; // e = a * prediction + c per axis
    std::array<double, 2> gain{0.0, 0.0};                  // 1 / a
    FrameGenEngineGain nearest;
    double gain_error{0.0};  // relative, the larger axis's
    double residual_px{0.0}; // median |g * (e - c) - prediction| in vector pixels
    double Corr2() const { return 0.5 * (fit[0].corr2 + fit[1].corr2); }
};

struct FrameGenEngineCalibration {
    // Every candidate, the best fit first.
    std::vector<FrameGenEngineCandidate> leaderboard;
    // Cockpit samples (nearer than kFrameGenEngineCockpit) with the head
    // included: e = a * p_r + b * p_t + c per axis (b / a about 1 when Frame
    // Generation's depth agrees with the game's), with the newest pair's
    // poses and with the pair before's (the lag test).
    std::array<FrameGenEngineAxisFit::Solution, 2> cockpit{};
    std::array<FrameGenEngineAxisFit::Solution, 2> cockpit_lag{};
    // Jitter: the spread across frames of each frame's intercept under the
    // cockpit fit, in vector pixels (the intercept over a, in NDC; none
    // without the fit), and of the frames' mean cockpit vectors, in the
    // vectors' own units (the jitter where the head was too still to fit).
    std::optional<std::array<double, 2>> intercept_spread_px;
    std::array<double, 2> intercept_spread{0.0, 0.0};
    std::uint32_t frames{0};
};
FrameGenEngineCalibration CalibrateFrameGenEngine(const std::vector<FrameGenEngineCalibrationFrame>& frames);

// --- Engine motion vectors: evidence and validation (stage 3) --------------
//
// Each frame whose vectors no gate holds back (FrameGenViewRequest::
// engine_motion) has its evidence taken on the GPU on a grid of
// kFrameGenEngineGrid squared samples (AppendEngineEvidence): kEngineReduce
// sums each group's samples by kind, kEngineSolve sums the groups, takes the
// frame's bias out and judges the frame (the verdict), and the backend reads
// the sums back for FrameGenEngineValidator, which works out the vectors'
// convention.
//
// kEngineReduce's kinds (options.x bits 0-3, those a dispatch sums
// together; the cockpit fit against the pair before alone):
//   cockpit: per axis, still content's decoded vectors e against what the
//     declared poses predict (C1: e = a * p_r + b * p_t + c), with the
//     cross-axis sums; and against what the measured flow says (C2: q, as
//     rendered with the head; h, with the head taken out);
//   photometric: per sample, how well the frame's luma follows each of 8
//     variants of the convention under test (y flipped, direction flipped,
//     head toggled; variant 0 the convention itself), no motion and the
//     measured flow (C3), with the cockpit's inliers, the samples moving,
//     the vectors' distance from the measured flow by depth band and the
//     measured flow's length (the stale test of head-excluded vectors);
//   lag: the field before scored against this frame pair, with this
//   frame's beside it on the same samples.
inline constexpr std::uint32_t kFrameGenEngineGrid = 128u;
inline constexpr std::uint32_t kFrameGenEngineKindCockpit = 1u;
inline constexpr std::uint32_t kFrameGenEngineKindPhotometric = 2u;
inline constexpr std::uint32_t kFrameGenEngineKindLag = 4u;
inline constexpr std::uint32_t kFrameGenEngineKindCockpitLag = 8u;
// Each group's texels in kEnginePartials, and the kinds' places among them
// (kEngineEvidence holds their sums in the same places).
inline constexpr std::uint32_t kFrameGenEnginePartialTexels = 32u;
inline constexpr std::uint32_t kFrameGenEngineCockpitTexel = 0u;      // 11 texels
inline constexpr std::uint32_t kFrameGenEnginePhotometricTexel = 11u; // 7
inline constexpr std::uint32_t kFrameGenEngineLagTexel = 18u;         // 2
inline constexpr std::uint32_t kFrameGenEngineCockpitLagTexel = 20u;  // 5
inline constexpr std::uint32_t kFrameGenEngineEvidenceTexels = 32u;
inline constexpr std::uint32_t kFrameGenEngineParamsTexels = 8u;
inline constexpr std::uint32_t kFrameGenEngineAxisTerms = 10u;
// The frame's verdict (kEngineParams texel 0's z, and texel 4's x with zeros
// after it, so that the texel's first 8 bytes are zero exactly when the
// vectors may be used; Lead's predicate is both eyes' together,
// kEngineVerdict): 0 when the vectors may be used, else why not (bits).
inline constexpr std::uint32_t kFrameGenEngineVerdictUnlocked = 1u;    // no convention locked
inline constexpr std::uint32_t kFrameGenEngineVerdictStale = 2u;       // the image read did not change while the head moved
inline constexpr std::uint32_t kFrameGenEngineVerdictCockpit = 4u;     // still content's vectors do not follow the head
inline constexpr std::uint32_t kFrameGenEngineVerdictPhotometric = 8u; // the luma follows them worse than the measured flow
inline constexpr std::uint32_t kFrameGenEngineVerdictLag = 16u;        // the vectors before follow this frame as well
inline constexpr std::uint32_t kFrameGenEngineVerdictJitter = 32u;     // jittered, with no still content to take the bias from
inline constexpr std::size_t kFrameGenEngineVerdictReasons = 6;
const char* FrameGenEngineVerdictName(std::size_t index); // "unlocked", "stale", ...

// --- Engine motion vectors: assist (stage 5) --------------------------------
//
// On frames whose evidence is taken (FrameGenViewRequest::engine_motion),
// after it (AppendEngineAssist): kEngineConvert gives each final-level flow
// cell two candidates from the raw vectors under its half-resolution
// texels, the nearest surface's and the farthest's (the background, the far
// sentinel included), each converted to Frame Generation's flow by the
// convention (the head's movement taken out through the declared poses at
// its depth); kEngineMerge keeps the measured flow, bit for bit, wherever the
// frame's verdict holds the vectors back, and elsewhere takes the candidate
// whose block cost (REFINE's own) beats the measured flow's (Assist; by a
// margin the tile's trust widens), polished by a texel where that matches
// clearly better, labelling each cell; kEngineTiles moves each tile's trust
// toward the share of its textured cells the vectors won.
//
// A cell's label (kEngineLabels, R32_UINT): bits 0-2 what moved it, bits 3-4
// the class of its vector (the engine's candidates': the head's movement, the
// world's, their own), bit 5 the previous frame did not see the content the
// vector taken moves (stage 8, FrameGenTuning::engine_visibility:
// kEngineConvert's seen test), bit 6 the frame's verdict held the vectors
// back, bit 7 the cell is textured (its block's luma varies: the tiles' share
// counts those, but those of bit 5); with the engine motion map (stage 7) or
// the seen test (kFrameGenEngineMergeDepths), bits 16-31 the depth of the
// surface the vector taken was chosen for (a half float; 0 elsewhere).
inline constexpr std::uint32_t kFrameGenEngineLabelSource = 7u;      // mask
inline constexpr std::uint32_t kFrameGenEngineLabelMeasured = 0u;    // the measured flow
inline constexpr std::uint32_t kFrameGenEngineLabelNear = 1u;        // the vectors: the nearest surface's
inline constexpr std::uint32_t kFrameGenEngineLabelFar = 2u;         // ... the farthest's
inline constexpr std::uint32_t kFrameGenEngineLabelZero = 3u;        // no motion (Lead)
inline constexpr std::uint32_t kFrameGenEngineLabelSearched = 4u;    // searched from the better of them and none (Lead)
inline constexpr std::uint32_t kFrameGenEngineLabelAbsent = 5u;      // measured: the vectors were cleared (an exact zero on far content the head moved)
inline constexpr std::uint32_t kFrameGenEngineLabelDisproved = 6u;   // measured: no depth under the cell the other eye did not disprove
inline constexpr std::uint32_t kFrameGenEngineClassShift = 3u;
inline constexpr std::uint32_t kFrameGenEngineClassHead = 1u;        // within a texel (or 8%) of no motion
inline constexpr std::uint32_t kFrameGenEngineClassWorld = 2u;       // ... of the world's motion (kWorldParams)
inline constexpr std::uint32_t kFrameGenEngineClassOwn = 3u;         // neither
inline constexpr std::uint32_t kFrameGenEngineLabelUnseen = 32u;     // the previous frame did not see its content (stage 8)
inline constexpr std::uint32_t kFrameGenEngineLabelInvalid = 64u;    // the frame's verdict held the vectors back
inline constexpr std::uint32_t kFrameGenEngineLabelTextured = 128u;
// The tiles' side in final-level cells.
inline constexpr std::uint32_t kFrameGenEngineTile = 8u;
// kEngineMerge's options.x: Assist's rule, or Lead's (stage 6), with no
// measured flow at all (FrameGenTuning::engine_predicate false); the labels
// keep their surface's depth (stage 7, FrameGenTuning::engine_map, and stage
// 8's seen test: input 5 the resolved depth).
inline constexpr std::uint32_t kFrameGenEngineMergeAssist = 1u;
inline constexpr std::uint32_t kFrameGenEngineMergeLead = 2u;
inline constexpr std::uint32_t kFrameGenEngineMergeUnmeasured = 4u;
inline constexpr std::uint32_t kFrameGenEngineMergeDepths = 8u;
// kEngineConvert's options.x: the camera from bit 4 (as kEngineReduce's),
// the frame before's tiles bound (input 3), the world's motion bound (input
// 4: the classes' world), the seen test (stage 8: input 5 the previous
// frame's resolved depth in place of the other view's kEngineParams, input
// 2 kEngineVerdict in place of the view's own, both eyes' verdict and the
// bias in it).
inline constexpr std::uint32_t kFrameGenEngineConvertTiles = 1u << 8;
inline constexpr std::uint32_t kFrameGenEngineConvertWorld = 1u << 9;
inline constexpr std::uint32_t kFrameGenEngineConvertSeen = 1u << 10;
// The tiles over a final-level extent.
inline FrameGenExtent FrameGenEngineTiles(FrameGenExtent cells) {
    return {(cells.width + kFrameGenEngineTile - 1) / kFrameGenEngineTile,
            (cells.height + kFrameGenEngineTile - 1) / kFrameGenEngineTile};
}
// The mode a submission's engine passes run in: tuning.engine_mode, no
// further than Assist when interpolating (Lead's model-driven flow needs
// Interpolate's own gate) unless FrameGenTuning::engine_interpolate.
FrameGenEngineMode FrameGenEngineModeFor(const FrameGenTuning& tuning);
// Stage 8: whether a submission interpolating from Assist takes the seen test
// on the cells' vectors (FrameGenTuning::engine_visibility). The test runs on
// views with the previous frame's depth (FrameGenViewRequest::
// depth_previous): kEngineSolve's stage 2 writes the verdict for both eyes
// (kEngineVerdict, as Lead's predicate) for kEngineConvert to read with the
// bias, which frees its input 5 for that depth; kEngineMerge takes a vector
// whose content the previous frame did not see without matching it (there is
// nothing there to match) where the tile trusts the vectors at all and the
// vector is of the head's or the world's class, and its label says so
// (kFrameGenEngineLabelUnseen, which kEngineTiles leaves out of the trust),
// with the depth of its surface.
// Backends make kEngineVerdict for such submissions as for Lead's.
bool FrameGenEngineVisibility(const FrameGenTuning& tuning);

// --- Engine motion vectors: lead (stage 6) ----------------------------------
//
// A view's vectors lead (FrameGenEngineLeads) where its evidence is taken in
// Lead with the convention locked: the plan takes the evidence right after
// the luma (without measured flow: Lead's photometric test, against no
// motion), then the frame's verdict for both eyes (kEngineSolve's stage 2:
// kEngineVerdict) becomes the predicate of the measured passes after it
// (downsample, search, refine), which Direct3D 12 skips where the vectors
// may be used and runs in the same submission where they may not, so
// kEngineMerge copies their flow then as Assist does. The downsample to the
// merge's match level is never skipped (it reads that luma). No optical flow
// hardware: the backend leaves it idle for such frames, and the flow ends at
// its level all the same (FrameGenTuning::hardware_level). kEngineMerge
// takes a vector unless it matches worse than no motion; elsewhere it
// searches from the better of the two. The world's motion is the
// application's (kWorldSet) before the conversion, or fitted to the merged
// flow after it.
inline constexpr std::uint8_t kFrameGenPredicateNone = 0;
inline constexpr std::uint8_t kFrameGenPredicateSkip = 1; // skipped where the frame's verdict lets the vectors be used
inline constexpr std::uint8_t kFrameGenPredicateSet = 2;  // its output (kEngineVerdict) is the predicate from here
bool FrameGenEngineLeads(const FrameGenViewRequest& request, const FrameGenTuning& tuning);

// Whether a session in Lead lets the vectors lead its frames or holds them
// at Assist, from the frames' verdicts as Lead judges them (the validator's
// lead_held, read back a few frames late; frames held at Assist are judged
// by Lead's photometric test too): Lead after 30 verdicts in a row that let
// the vectors be used; held at Assist for 300 real frames when more than
// 10% of the last 30 frames' verdicts held them back, then Lead again after
// 30 in a row. A session starts at Assist.
class FrameGenEngineLeadControl {
  public:
    // Frames whose verdict was read since the last call, and those of them
    // whose verdict held the vectors back (on either eye) as Lead judges it:
    // taken as read in that order, the held ones last.
    void AddVerdicts(std::uint64_t frames, std::uint64_t held);
    // A real frame analysed while the session is in Lead.
    void AddFrame();
    bool Leads() const { return leads_; }
    // Session totals: times held at Assist, and back to Lead after.
    std::uint64_t Demotions() const { return demotions_; }
    std::uint64_t Promotions() const { return promotions_; }

  private:
    void Update();
    bool leads_{false};
    std::uint32_t held_frames_{0}; // real frames still to hold at Assist
    std::uint32_t streak_{0};      // verdicts in a row that let the vectors be used
    std::deque<std::uint8_t> window_; // the last 30 frames' verdicts, 1 held back
    std::uint64_t demotions_{0};
    std::uint64_t promotions_{0};
};

// One view's evidence for a frame, as read back (kEngineEvidence, the
// solve's kEngineParams), with what it was taken for.
struct FrameGenEngineEvidence {
    // Cockpit kind. C1 per axis (e in the vectors' decoded units, p in NDC),
    // the sums of e_x p_r,y and e_y p_r,x (an axis swap shows there), and C2
    // per axis with q as p_r and h as p_t, with the sum of |q - h|^2.
    std::array<FrameGenEngineAxisFit, 2> cockpit{};
    std::array<double, 2> swapped{};
    std::array<FrameGenEngineAxisFit, 2> measured{};
    double head_gap{0.0};
    // C1 against the pair before (FrameGenViewRequest::engine_lag), when taken.
    bool lag{false};
    std::array<FrameGenEngineAxisFit, 2> cockpit_lag{};
    // Photometric kind: the 3x3 luma error summed per variant, of no motion
    // and of the measured flow; the textured samples the luma was seen at,
    // those with measured flow, those the vectors move more than a pixel
    // where the previous frame was seen under their reading too (with
    // variant 0's and no motion's error there), those where the
    // vectors explain the luma about as well as the measured flow; still
    // near content and its inliers; the vectors' distance from the measured
    // flow (full-resolution pixels) summed by band (nearer than 4 m, from
    // 30 m, the sky) with the samples; the head movement and vector length
    // (pixels) summed over the samples with valid vectors; and the measured
    // flow's length (pixels) summed over those with measured flow.
    std::array<double, 8> variants{};
    double zero{0.0};
    double measured_cost{0.0};
    double textured{0.0};
    double with_measured{0.0};
    double moving{0.0};
    double variant_moving{0.0};
    double zero_moving{0.0};
    double wins{0.0};
    double inliers{0.0};
    double cockpit_samples{0.0};
    std::array<double, 3> epe{};
    std::array<double, 3> epe_samples{};
    double head_px{0.0};
    double vectors_px{0.0};
    double valid{0.0};
    double flow_px{0.0};
    // Lag kind (when the field before was the frame before's): the error of
    // the field before and of this frame's, on the samples both have, and
    // on those moving.
    bool lag_photometric{false};
    double lag_cost{0.0};
    double lag_variant{0.0};
    double lag_samples{0.0};
    double lag_cost_moving{0.0};
    double lag_variant_moving{0.0};
    double lag_moving{0.0};
    // The solve: the bias taken out (uv), the verdict and whether the image
    // read was stale.
    std::array<float, 2> bias{};
    std::uint32_t verdict{0};
    bool stale{false};
    // What it was taken for: whether the frame may calibrate, the view's
    // half-resolution extent, the vectors' region and the color view.
    bool calibrate{false};
    FrameGenExtent l1;
    FrameGenExtent vectors;
    FrameGenExtent color;
};
// A view's evidence from kEngineEvidence's and kEngineParams' texels
// (RGBA32F, kFrameGenEngineEvidenceTexels and kFrameGenEngineParamsTexels),
// taken with `convention`: the evidence passes sum the cockpit kinds' e as
// it reads the vectors (its gain times e less its offset), taken back here
// to e as decoded.
FrameGenEngineEvidence ReadFrameGenEngineEvidence(const float* evidence, const float* params,
                                                  const FrameGenEngineConvention& convention);

// A frame's evidence, every view's, with the convention it was taken with.
struct FrameGenEngineFrameEvidence {
    FrameGenEngineConvention convention;
    bool locked{false};
    std::vector<FrameGenEngineEvidence> views;
};

// The validator as the log tells it (FrameGenEngineValidator::Report).
struct FrameGenEngineValidation {
    enum class State : std::uint8_t { kProbing, kCalibrating, kLocked, kSuspended, kDisabled };
    State state{State::kProbing};
    FrameGenEngineConvention convention; // under test, or locked
    std::string name;                    // its canonical gain's name ("ndc", ...), or "" before one
    bool fixed{false};                   // VECTORXR_FRAMEGEN_ENGINE_MV_CONVENTION
    bool prior{false};                   // the game's table entry
    std::uint32_t decisions{0};          // locks, suspensions, disables and candidates
    std::string reason;                  // of the last decision
    // Session totals: frames read, batches judged, the last batch's fit
    // (gain, b/a: 0 without translation), the jitter's spread across its
    // frames (vector pixels), and how many batches in a row the pair before
    // fitted better (lag: 3).
    std::uint64_t frames{0};
    std::uint64_t batches{0};
    std::array<double, 2> gain{};
    std::array<double, 2> ratio{};
    std::array<double, 2> corr2{};
    std::array<double, 2> jitter_px{};
    std::uint32_t lag_batches{0};
    bool lag{false};
    // The last photometric batch: "passed", or what failed; and how many
    // passed in a row.
    std::string photometric;
    std::uint32_t photometric_passed{0};
    // Views judged, and those whose verdict held them back per reason
    // (kFrameGenEngineVerdict* bit order); frames whose verdict held them
    // back on either view (the eyes take them, or not, together), and those
    // Lead's would have (stage 6: the luma following the vectors worse than
    // no motion in place of Assist's test against the measured flow, the
    // other reasons as they are), which Lead's FrameGenEngineLeadControl
    // counts against `frames`: a session held at Assist leads again only
    // where Lead's own test lets it.
    std::uint64_t verdicts{0};
    std::uint64_t invalid{0};
    std::uint64_t held{0};
    std::uint64_t lead_held{0};
    std::array<std::uint64_t, kFrameGenEngineVerdictReasons> reasons{};
    // The photometric evidence summed (FrameGenEngineEvidence's).
    std::array<double, 3> epe{};
    std::array<double, 3> epe_samples{};
    double variant{0.0};
    double zero{0.0};
    double measured_cost{0.0};
    double textured{0.0};
    double with_measured{0.0};
    double lag_cost{0.0};
    double lag_variant{0.0};
    // Stage 5, the backend's (FrameGenGpu::EngineStatus; the validator
    // leaves them): frames the vectors were merged into, and of their flow
    // cells the textured ones and those the vectors moved.
    std::uint64_t merged{0};
    double textured_cells{0.0};
    double moved_cells{0.0};
    // Stage 7, the backend's: views' frames written with the engine motion
    // map, and those of them that read the map built for an earlier frame
    // again (FrameGenTuning::engine_map_reuse).
    std::uint64_t maps{0};
    std::uint64_t maps_reused{0};
};
const char* ToString(FrameGenEngineValidation::State state); // "probing", "calibrating", ...

// Works out a game's motion vector convention from the evidence on its
// frames (FrameGenEngineEvidence), and keeps checking it.
//   Batches: the C1 sums of frames that may calibrate, until each axis's
//     head rotation spreads by 300 * (3 / W1)^2 (NDC^2) over 3 frames or
//     more (300 frames without: the batch starts over); solved per axis and
//     classified: its gain (1 / a) within 10% of a canonical one with
//     corr^2 >= 0.7 and b / a in [0.75, 1.35] (head included; |b / a| <
//     0.25: rotation only; no translation to tell: head included), or C2's
//     head-excluded target explaining the vectors (corr^2 >= 0.7) while by
//     the gain it gives them still content's vectors are near zero in NDC
//     (head excluded); else unknown, as where the other axis's rotation
//     explains an axis better.
//   Photometric batches (C3): the photometric sums of frames taken with the
//     convention under test, 2000 textured samples or more over 3 frames:
//     variant 0 beats every other variant by 15%, the moving content's no
//     motion by 15%, the field before by 10%, and with measured flow comes
//     within 10% of it, as well as it on 70% of the samples.
//   Adopted (locked) after 3 batches in a row of one convention (1 when it is
//     the prior or fixed one, never 0) with the last 2 photometric batches
//     passing, unless the pair before fitted better in 3 batches in a row
//     (the vectors come a frame late). Jitter: the last 30 frames'
//     intercepts under their batch's fit spread by more than 0.15 vector
//     pixels about a mean within 1. Without jitter, a mean of 0.1 vector
//     pixels or more is the convention's offset.
//   Locked: suspended by a batch of another convention (corr^2 >= 0.7), 2
//     photometric batches 30% worse than the measured flow, more than 20% of
//     the last 90 frames held back by their verdict, or the lag; after 10 s
//     suspended it calibrates again with that convention as its prior.
//   Disabled: 3 suspensions within 5 minutes, or no lock over 5 minutes of
//     batches (unlocked, the time from each batch judged to the next, up to
//     2 s of it each: a longer gap had no movement to judge, or no frames).
//     A lack of still content never disables anything: it only leaves
//     batches unfinished.
class FrameGenEngineValidator {
  public:
    using State = FrameGenEngineValidation::State;
    // The game's table entry (FrameGenEnginePriorFor): one batch adopts it.
    void SetPrior(const FrameGenEngineConvention& convention);
    // VECTORXR_FRAMEGEN_ENGINE_MV_CONVENTION: only this one is ever under
    // test or locked.
    void Fix(const FrameGenEngineConvention& convention);
    // Tests: this one locked from now on, whatever the evidence says (each
    // frame's verdict still holds the vectors back where it fails): what the
    // vectors do once locked, tested apart from working out the convention.
    void LockForTest(const FrameGenEngineConvention& convention);
    // A frame's evidence, at `seconds` (any steady clock).
    void Add(const FrameGenEngineFrameEvidence& frame, double seconds);
    State GetState() const { return state_; }
    bool Locked() const { return state_ == State::kLocked; }
    // The convention evidence is taken with: under test, or locked.
    const FrameGenEngineConvention& Convention() const { return candidate_; }
    std::uint32_t Decisions() const { return report_.decisions; }
    FrameGenEngineValidation Report() const;

  private:
    struct Batch {
        std::array<FrameGenEngineAxisFit, 2> cockpit{};
        std::array<double, 2> swapped{};
        std::array<FrameGenEngineAxisFit, 2> measured{};
        // The frames' own cockpit sums (each frame's intercept), and the
        // cockpit on frames fitted against the pair before, with that fit.
        std::vector<std::array<FrameGenEngineAxisFit, 2>> frames;
        std::array<FrameGenEngineAxisFit, 2> lagged_now{};
        std::array<FrameGenEngineAxisFit, 2> lagged{};
        FrameGenExtent l1, vectors, color;
    };
    struct Photometric {
        FrameGenEngineEvidence sums;
        std::uint32_t frames{0};
    };
    struct Classified {
        std::optional<FrameGenEngineConvention> convention;
        std::string name;
        std::string why; // unknown: why
        double corr2{0.0};
    };
    Classified Classify(const Batch& batch);
    void JudgeBatch(double seconds);
    void JudgePhotometric(double seconds);
    void TryAdopt();
    void Decide(State state, const std::string& reason);
    void Suspend(const std::string& reason, double seconds);
    void StartCandidate(const FrameGenEngineConvention& convention, const std::string& name, bool prior);

    State state_{State::kProbing};
    FrameGenEngineConvention candidate_;
    std::optional<FrameGenEngineConvention> prior_;
    std::optional<FrameGenEngineConvention> fixed_;
    bool candidate_prior_{false}; // the candidate is the prior (or fixed) one: one batch adopts it
    bool held_for_test_{false};   // LockForTest: the verdicts are counted, nothing else changes
    std::uint32_t agreeing_{0};   // batches in a row of the candidate
    std::uint32_t passed_{0};     // photometric batches in a row passing
    std::uint32_t worse_{0};      // ... locked, worse than the measured flow
    std::uint32_t lagging_{0};    // batches in a row the pair before fitted better
    bool jitter_{false};
    Batch batch_;
    Photometric photometric_;
    std::deque<std::array<double, 2>> intercepts_; // the last batches' frames' intercepts (vector pixels)
    std::deque<std::uint8_t> verdicts_; // locked: the last 90 frames, 1 held back
    std::deque<double> suspensions_;    // when, the last 5 minutes'
    double suspended_at_{0.0};
    std::optional<double> last_batch_; // when the last batch was judged
    double unknown_seconds_{0.0};      // unlocked: the batches' time (see Disabled above)
    // The newest evidence's vectors and color extents (canonical names).
    std::pair<FrameGenExtent, FrameGenExtent> extents_{};
    FrameGenEngineValidation report_;
};

// The convention a game is expected to use (a table by executable,
// extension and graphics API: MSFS 2024's XR_FB_space_warp on Direct3D 12),
// else the specification's where the API fixes the y axis: Vulkan-style NDC
// (y down) for XR_EXT_frame_synthesis on any API, and for XR_FB_space_warp
// from a Vulkan game (its NDC); none for the rest. `executable` is the file
// name, any case; `api` the game's graphics API as a backend names it
// ("D3D12", "Vulkan": a Vulkan game on the bridge's Direct3D 12 backend is
// "Vulkan").
std::optional<FrameGenEngineConvention> FrameGenEnginePriorFor(const std::string& executable, bool ext,
                                                               const std::string& api);

// How much faster or slower the head turned between `previous` and `newest`
// than between `before` and `previous` (degrees per frame, per frame).
double FrameGenAngularAcceleration(const FrameGenViewGeometry& newest, const FrameGenViewGeometry& previous,
                                   const FrameGenViewGeometry& before);

// --- Engine motion vectors: the frame gates (stage 1) ----------------------
//
// Whatever a frame's vectors show, they cannot be used for it where a gate
// says so (G1-G9, bits; 0: none does). The presenter checks them in Generate
// from the frame's record, the record of the frame generated from before it,
// and what it knows of the frame.
inline constexpr std::uint32_t kFrameGenEngineNoStruct = 1u;   // G1, G2: a view without a structure the vectors can be read by
inline constexpr std::uint32_t kFrameGenEngineSkip = 2u;       // G4: the game marked the frame FRAME_SKIP
inline constexpr std::uint32_t kFrameGenEnginePairing = 4u;    // G3, G5: the record before is not this frame's pair
inline constexpr std::uint32_t kFrameGenEngineCut = 8u;        // G6: the application's space jumped (a camera cut)
inline constexpr std::uint32_t kFrameGenEngineDecode = 16u;    // G7: the depth was decoded as another frame described it
inline constexpr std::uint32_t kFrameGenEngineRecreate = 32u;  // G8: the game made a swapchain in the last 2 frames...
inline constexpr std::uint32_t kFrameGenEngineSettle = 64u;    // ...or in the last 3 s
// G9: the frame's color was not captured at its release, or the frame is
// not one the engine path serves (just in time, two views, no quad views).
inline constexpr std::uint32_t kFrameGenEngineUncaptured = 128u;
// G10 (stage 9): the newest censuses find one view's vectors exactly zero
// everywhere and another's not: the game writes one eye's alone (Star
// Citizen fills one eye's depth only). Neither eye's is used: one eye moved
// by the game's vectors and the other by measured flow would not match.
inline constexpr std::uint32_t kFrameGenEngineOneEye = 256u;
inline constexpr std::size_t kFrameGenEngineGateCount = 9;
// Bit `index`'s name in the summaries: "noStruct", "skip", "pairing", "cut",
// "decode", "recreate", "settle", "uncaptured", "oneEye".
const char* FrameGenEngineGateName(std::size_t index);
// G8's settle: how long after the game last made a swapchain its vectors
// wait (in a Vulkan-bridged session, before they are read at all).
inline constexpr double kFrameGenEngineSettleSeconds = 3.0;

// One view's structure as the gates read it.
struct FrameGenEngineGateView {
    std::uint32_t view{0};
    std::uint64_t vectors{0};           // the motion vector swapchain
    std::array<std::int32_t, 4> rect{}; // its region: x, y, width, height
    // No problems with the structure (ValidateEngineMotionView), and a
    // swapchain the presenter tracks, of float texels and one sample (G2).
    bool readable{false};
    bool frame_skip{false};
    FrameGenDepthEncoding depth; // the structure's minDepth, maxDepth, nearZ and farZ
};

// A frame's record (FrameGenEngineMotionFrame) as the gates read it.
struct FrameGenEngineGateRecord {
    std::int64_t display_time{0};      // the time the game ended the frame with
    std::uint64_t projection_frame{0}; // the layer's count of frames with a projection (0: none here)
    bool complete{false};              // every view carried a structure, of one extension
    std::vector<FrameGenEngineGateView> views;
    bool cut{false}; // its appSpaceDeltaPose is a camera cut (FrameGenEngineCuts)
    // The real frame Frame Generation generated from with it (the presenter's
    // frame sequence; 0: none).
    std::uint64_t sequence{0};
};

// What the presenter knows of the frame it generates from.
struct FrameGenEngineGateFacts {
    std::size_t views{0};     // the projection's
    std::int64_t end_time{0}; // the display time the game ended the frame with: its record's
    // The real frame generated from before it, frames begun over and never
    // ended after it aside (Frame Generation bridges those; 0: none, or
    // forgotten since: a pause, a frame the layer abandoned, a failure).
    std::uint64_t previous_sequence{0};
    bool continuous{false}; // it is the frame right after that one, in the same space, with as many views
    bool paused{false};     // past the pause limit after that one
    // Per projection view: the encoding the depth captured for the frame was
    // decoded with (none: no depth captured).
    std::vector<std::optional<FrameGenDepthEncoding>> decoded;
    std::uint64_t frames_since_swapchain{~0ull}; // real frames since the game made a swapchain
    double seconds_since_swapchain{1e9};
    bool captured{false}; // every view's color was captured at its release
    bool just_in_time{false};
    bool composed{false}; // quad views composed by Frame Generation
    // The views' newest censuses: one view's vectors exactly zero everywhere
    // read, another's not (G10).
    bool one_eye{false};
};

// The gates holding a frame's vectors back: `record` is the frame's (none
// where the layer handed none over), `previous` the record of the frame
// generated from before it.
std::uint32_t FrameGenEngineGates(const FrameGenEngineGateRecord* record, const FrameGenEngineGateRecord* previous,
                                  const FrameGenEngineGateFacts& facts);

// G6: whether a frame's appSpaceDeltaPose is a camera cut rather than the
// application's own movement: further than max(50 m, 8 x the median distance
// of the last 30 frames + 1 m), or turned more than 10 degrees. Until frames
// are known the median is 0 (50 m); every frame with a finite delta joins it,
// a cut too.
class FrameGenEngineCuts {
  public:
    // The frame's delta (a unit quaternion, meters): whether it is a cut.
    bool Add(const std::array<float, 4>& orientation, const std::array<float, 3>& position);
    double Median() const;
    void Reset() { distances_.clear(); }

  private:
    std::deque<double> distances_; // the last 30 frames'
};

// Pivot's change to a view (its reverse delta, applied in the application's
// space): the pose Frame Generation is told is `change` times the pose the
// game rendered with.
struct FrameGenPoseChange {
    std::array<float, 4> orientation{0.0f, 0.0f, 0.0f, 1.0f};
    std::array<float, 3> position{0.0f, 0.0f, 0.0f};
};
FrameGenPoseChange FrameGenDeclaredChange(const FrameGenViewGeometry& game, const FrameGenViewGeometry& declared);
// Whether that change moved between two frames: more than 0.05 degrees or
// 0.5 mm. The vectors are calibrated against the declared poses only while
// it holds still.
bool FrameGenDeclaredChangeMoved(const FrameGenPoseChange& before, const FrameGenPoseChange& now);

// --- Engine motion vectors: the world's motion from the application's (stage 4)
//
// A game sending appSpaceDeltaPose says how its application space moved from
// the frame before: a still world point is X(N) = R_D X(N-1) + p_D in it.
// With the poses the game rendered both frames with (R_gN, c_gN; R_gP, c_gP)
// and the relative pose Frame Generation is told (Q_d, t_d, as the plan's
// constants carry it: Pivot's change to the views in it), that is the
// world's motion the fit (kWorldReduce, kWorldSolve) estimates from the
// measured flow, exactly: in the newest view's space, the head held as the
// declared poses hold it, a world point P at N-1 is at R_w P + t_w at N, with
//   G = R_gP^T R_D^T R_gN,  g = R_gP^T (R_D^T (c_gN - p_D) - c_gP),
//   R_w = G^T Q_d,          t_w = s_t G^T (t_d - g).
// `sign` -1 takes the delta's rotation conjugated (which way a game turns it
// is calibrated, as s_t, the scale between its meters and the depth's, is:
// FrameGenWorldDeltaCalibration).
struct FrameGenEngineWorld {
    std::array<float, 3> rotation{};    // w = 2 sign(q.w) q.xyz of R_w, radians (kWorldParams texel 0)
    std::array<float, 3> translation{}; // t_w, meters (texel 1)
    std::array<float, 4> quaternion{0.0f, 0.0f, 0.0f, 1.0f}; // R_w, w >= 0
    bool valid{false}; // every input and output finite
};
FrameGenEngineWorld FrameGenEngineWorldParams(const FrameGenViewGeometry& game_newest,
                                              const FrameGenViewGeometry& game_previous,
                                              const FrameGenViewGeometry& declared_newest,
                                              const FrameGenViewGeometry& declared_previous,
                                              const std::array<float, 4>& delta_orientation,
                                              const std::array<float, 3>& delta_position, int sign, float scale);

// How far Frame Generation goes with the application's movement
// (VECTORXR_FRAMEGEN_ENGINE_DELTA): calibrate compares every world fit with
// it (generated frames are made as without it); on takes the world's motion
// from it once the comparison locked (FrameGenTuning::world_delta).
enum class FrameGenWorldDeltaMode : std::uint8_t { kOff, kCalibrate, kOn };
const char* ToString(FrameGenWorldDeltaMode mode); // "off", "calibrate", "on"
// "calibrate" or "1" (any case for calibrate); anything else is off.
FrameGenWorldDeltaMode ParseFrameGenWorldDeltaMode(const std::string& value);
// "sign,scale" (VECTORXR_FRAMEGEN_ENGINE_DELTA_FIXED: "1,1", "-1,1.05"): the
// sign 1 or -1, the scale within the calibration's range; none otherwise.
std::optional<std::pair<int, float>> ParseFrameGenWorldDeltaFixed(const std::string& text);

// The fit runs before kWorldSet on every this-many-th frame that takes the
// application's movement: the calibration's watchdog (the filters read the
// set motion all the same).
inline constexpr std::uint64_t kFrameGenWorldDeltaWatchdog = 30;

// One view's world fit as kWorldSolve left it (kWorldParams texels 4 and 5,
// its copy of texels 0 and 1) beside what the model needs for the frame: its
// request's poses and delta.
struct FrameGenWorldFit {
    std::array<float, 3> rotation{};
    std::array<float, 3> translation{};
    bool valid{false}; // the fit solved
    FrameGenViewGeometry game_newest;
    FrameGenViewGeometry game_previous;
    FrameGenViewGeometry newest; // declared
    FrameGenViewGeometry previous;
    std::array<float, 4> delta_orientation{0.0f, 0.0f, 0.0f, 1.0f};
    std::array<float, 3> delta_position{0.0f, 0.0f, 0.0f};
};

// The calibration as the log tells it (FrameGenGpu::WorldDeltaStatus).
struct FrameGenWorldDeltaStatus {
    FrameGenWorldDeltaMode mode{FrameGenWorldDeltaMode::kOff};
    bool sky{false}; // VECTORXR_FRAMEGEN_ENGINE_SKY=1
    // Locked, with the rotation's sign and the translation's scale; fixed
    // (VECTORXR_FRAMEGEN_ENGINE_DELTA_FIXED) until a drop.
    bool locked{false};
    bool fixed{false};
    int sign{1};
    float scale{1.0f};
    std::uint32_t decisions{0}; // locks and drops
    std::string reason;         // of the last
    std::string refused;        // a VECTORXR_FRAMEGEN_ENGINE_DELTA_FIXED that is none
    bool unread{false};         // the fits' readback could not be made: no calibration, the fit only this session
    // Since the calibration (re)started: frames with a fit beside the delta,
    // those informative (a fit moving 0.5 m or turning 0.002 radians a frame),
    // those turning; the fitted rotation's correlation with the delta's under
    // each sign (+1, -1), the fitted translation's under the better one, and
    // its scale (sum t_fit . t_D / sum |t_D|^2).
    std::uint64_t frames{0};
    std::uint64_t informative{0};
    std::uint64_t turning{0};
    std::array<double, 2> rotation_correlation{};
    double translation_correlation{0.0};
    double fitted_scale{0.0};
    // Session totals: the watchdog's checks while locked (frames whose model
    // moves 0.5 m or more), those whose fit is 25% off the model's
    // translation, the last one's |t_fit - t_D| / |t_D|, and the drops back
    // to the fit (10 such checks in a row); and frames the application's
    // movement stood in for the fit (the backend's count).
    std::uint64_t checks{0};
    std::uint64_t failed{0};
    double last_error{0.0};
    std::uint64_t drops{0};
    std::uint64_t set{0};
};

// Calibrates the application's movement against the world fit. Frames whose
// fit moves 0.5 m or turns 0.002 radians a frame (per view) are compared with
// the model under either sign of the delta's rotation (scale 1). The sign
// whose rotation correlates best with the fitted one is taken (that needs
// turns: 30 such frames or more), and s_t = sum t_fit . t_D / sum |t_D|^2.
// After 300 informative frames, with both correlations above 0.9 and s_t in
// [0.7, 1.4], it locks. Locked, each fit read is a check of the model (where
// it moves 0.5 m or more): 10 checks in a row 25% off its translation drop it
// back to the fit, and it calibrates again from scratch.
class FrameGenWorldDeltaCalibration {
  public:
    // VECTORXR_FRAMEGEN_ENGINE_DELTA_FIXED: locked from the start with these.
    void Fix(int sign, float scale);
    // A frame's fits (those that did not solve, or whose model is not
    // finite, are left out).
    void Add(const std::vector<FrameGenWorldFit>& fits);
    bool Locked() const { return status_.locked; }
    int Sign() const { return status_.sign; }
    float Scale() const { return status_.scale; }
    const FrameGenWorldDeltaStatus& Status() const { return status_; }

  private:
    void Restart();
    // Sums over informative views: the fitted rotation's and translation's
    // squares, and per sign their products with the model's and its squares.
    double rotation_squares_{0.0};
    double translation_squares_{0.0};
    std::array<double, 2> rotation_products_{};
    std::array<double, 2> rotation_model_{};
    std::array<double, 2> translation_products_{};
    std::array<double, 2> translation_model_{};
    std::uint32_t failing_{0}; // checks in a row 25% off
    FrameGenWorldDeltaStatus status_;
};

// --- Research switches ------------------------------------------------------

// A research switch's value: the environment's, else, for the engine motion,
// depth and synthesis research's switches (VECTORXR_FRAMEGEN_ENGINE_*,
// VECTORXR_FRAMEGEN_DEPTH_*, VECTORXR_FRAMEGEN_SYNTH_*,
// VECTORXR_FRAMEGEN_WORLD), a NAME=VALUE line of
// %LOCALAPPDATA%\VectorXR\framegen-research.txt, read at each call: a flight
// changes them between a game's sessions without signing out to change the
// environment. None where neither has it (an empty value is none).
std::optional<std::string> ReadResearchSwitch(const char* name);
// A session's switches start here (FrameGenPresenter::Start): every switch
// the file gives from now on is told again, those not told yet forgotten.
void ResetResearchFileSwitches();
// The switches ReadResearchSwitch took from the file ("NAME=VALUE") since
// ResetResearchFileSwitches, each once: those no earlier call returned.
std::vector<std::string> TakeResearchFileSwitches();
// How many reads the file answered in the process (a session's: the count
// after its reads against the count before).
std::uint64_t ResearchFileReads();

// Engine motion vectors: %LOCALAPPDATA%\VectorXR\engine-motion-<exe>.removed,
// which the Direct3D 12 backend writes when the device is removed within 2 s
// of reading this game's motion vectors, and the Vulkan bridge when the
// game's Vulkan device is lost within 2 s of its work for them. While it is
// there, sessions of this game read none (deleting it reads them again).
// Empty without %LOCALAPPDATA%.
std::filesystem::path FrameGenEngineRemovedPath();
// Writes that file: `cause` ("The GPU device was removed (hr=...)") and what
// it means. Returns its path (empty: none written).
std::filesystem::path WriteFrameGenEngineRemoved(const std::string& cause);

} // namespace depthxr
