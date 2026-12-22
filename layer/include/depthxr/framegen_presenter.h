#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <vector>

#include <openxr/openxr.h>

#include "depthxr/engine_motion.h"
#include "depthxr/framegen_auto.h"
#include "depthxr/framegen_gpu.h"
#include "depthxr/framegen_source_budget.h"
#include "depthxr/framegen_trace.h"
#include "depthxr/settings.h"

namespace depthxr {

class GameContextLock;

class Logger;

// Downstream calls the presenter makes for the frames it submits. `submit`
// is the layer's normal final submission path (OSD overlay included), so
// generated frames carry every layer a real frame would.
struct FrameGenRuntimeCalls {
    std::function<XrResult(XrSession, const XrFrameWaitInfo*, XrFrameState*)> wait;
    std::function<XrResult(XrSession, const XrFrameBeginInfo*)> begin;
    std::function<XrResult(XrSession, const XrFrameEndInfo*)> submit;
};

struct FrameGenSwapchainDispatch {
    PFN_xrEnumerateSwapchainFormats formats{};
    PFN_xrCreateSwapchain create{};
    PFN_xrDestroySwapchain destroy{};
    PFN_xrEnumerateSwapchainImages images{};
    PFN_xrAcquireSwapchainImage acquire{};
    PFN_xrWaitSwapchainImage wait{};
    PFN_xrReleaseSwapchainImage release{};
    // Research only (VECTORXR_FRAMEGEN_SYNTH_EYE_PROBE): where the runtime
    // puts the views at each generated frame's display time. Never called
    // with the switch off; null, the probe has nothing to ask.
    PFN_xrLocateViews locate_views{};
};

// How a session's images reach the runtime, as engine motion vectors are
// read (FrameGenPresenter::NoteEngineMotion).
enum class FrameGenEngineBridge : std::uint8_t {
    kNone,   // the game's own images
    kD3D11,  // the Direct3D 11 bridge: the game's depth stays its own, so its vectors are never read
    kVulkan, // the Vulkan bridge: the runtime's images get the game's vectors at the bridge's copies
};

// A Vulkan-bridged session's way to have images of the game's motion vectors
// reach the runtime's images at the frame's end (VulkanBridge::EndFrameMotion):
// per (swapchain, image) whether it was copied.
using FrameGenMotionHandOver =
    std::function<std::vector<bool>(const std::vector<std::pair<XrSwapchain, std::uint32_t>>&)>;

enum class FrameGenState {
    kOff,         // not enabled for this session, toggled off, or turned off in settings
    kWaiting,     // enabled, waiting for a steady renderable cadence
    kActive,      // generating frames
    kPaused,      // stood down after a runtime, GPU or threading problem; retries itself
    kUnavailable, // this session cannot generate frames (API, format, GPU setup)
};

const char* ToString(FrameGenState state);

// Whether generated frames use the game's depth, and if not, why.
enum class FrameGenDepthState {
    kUnknown,     // no frames generated yet
    kNotSent,     // the game sends no depth with its views
    kNotReadable, // sent, but this graphics API's depth is not read yet (Direct3D 12 only)
    kChecking,    // being checked against the other eye
    kInUse,
    kEmpty,       // sent but holds nothing near (games that only fill it with their own reprojection on)
    kUnusable,    // does not line the eyes up
};

const char* ToString(FrameGenDepthState state); // "unknown", "not-sent", ... (relay names)

struct FrameGenStatus {
    FrameGenState state{FrameGenState::kOff};
    std::string reason;
    FrameGenSynthesisMode mode{FrameGenSynthesisMode::kInterpolate};
    double app_fps{0.0};
    double output_fps{0.0};   // frames submitted to the runtime per second
    // Of those, frames showing something the frame before did not (a new
    // generated or real frame): repeats of the last image when generation
    // or the game ran late are left out.
    double distinct_fps{0.0};
    double gpu_ms{-1.0};
    // The source actually used for the latest real frame, the Interpolate
    // control, and its last decision (also used by the OSD and status file).
    std::string interpolate_flow_active;
    std::string interpolate_flow_mode;
    std::string interpolate_flow_reason;
    std::uint64_t interpolate_flow_switches{0};
    std::uint64_t interpolate_flow_probes{0};
    std::uint64_t interpolate_flow_fallbacks{0};
    bool interpolate_flow_probing{false};
    std::uint64_t generated{0};
    std::uint64_t repeated{0};
    std::uint64_t failures{0};
    std::uint64_t demoted{0};
    // Frames the application began a new frame over before ending them
    // (OpenXR discards those): dropped, never demotions.
    std::uint64_t abandoned{0};
    std::uint64_t captured{0};
    bool retry_pending{false};
    std::uint32_t multiplier{2}; // headset frames per real frame in use
    bool automatic{false};       // the multiplier is chosen automatically
    bool full_rate{false};       // automatic and the app holds full refresh
    // Automatic: the game's rate below which it steps up (0 while it would
    // not: no higher step, held at full rate, video memory near its
    // budget; at full rate Dynamic's share of the refresh rate, engaged the
    // rate at which frames take over 1.25 times their refreshes), and the
    // game's own rate (its time per frame, the hold left
    // out) from which it tries one step down (0 at full rate). Frames per
    // second, on the grid the game's frames are timed by (grid_period_ns).
    double auto_step_up_below_fps{0.0};
    double auto_step_down_above_fps{0.0};
    // ...and that own rate as measured, presenting from its own thread (0
    // until measured, or inline, where the game's waits say nothing of it).
    double auto_game_own_fps{0.0};
    // Automatic: the session's frames left out of its cadence because they
    // had no projection layer / were the first after a pause / were late
    // around a swapchain being made or destroyed (FrameGenAutoRules).
    std::uint64_t auto_left_no_projection{0};
    std::uint64_t auto_left_pause{0};
    std::uint64_t auto_left_swapchain{0};
    // Grid periods per real frame, measured frame by frame (smoothed; 0
    // until measured): what a fixed or Auto multiplier becomes for a slower
    // game.
    double refreshes_per_real_frame{0.0};
    // Sharpening & Color: Frame Generation composes the game's quad views
    // just in time on a backend that gives the composed eyes the sharpening
    // and the color (SetOutputColor). Every other frame, generated from or
    // shown as it is, comes processed from the layer's own pass before Frame
    // Generation.
    bool applies_color{false};
    // Over-prediction dampening (FrameGenSettings::prediction_dampening): the
    // share of Frame Generation's lead the newest frame's head pose went
    // without (0 to 1; it ramps), how far back that put its pose time, and
    // whether a layer above already scales the game's display times down.
    double dampening{0.0};
    double dampening_ms{0.0};
    bool dampening_layer_above{false};
    // Dynamic: the app runs at its own rate and generated frames fill the
    // refreshes between; `multiplier` is then the typical refreshes per real
    // frame.
    bool dynamic{false};
    // Dynamic standing by: the game holds most of the refresh rate, so its
    // frames pass straight through (full_rate is set too).
    bool standby{false};
    std::string dynamic_reason; // why Dynamic last engaged, stood down or stayed standing by
    std::uint64_t dynamic_engagements{0};
    std::uint64_t dynamic_stand_downs{0}; // benefit guard and runtime halving stand-downs (probes not included)
    std::uint64_t dynamic_probes{0};
    // The runtime holds the frames Frame Generation presents to half its
    // refresh rate, or a third or a quarter of it (runtime or headset
    // smoothing, or a frame rate limit, can do that): reported from the
    // presenter thread's waits, and kept until those or, passing frames
    // through, the game's own show every refresh again.
    bool runtime_halving{false};
    // The OpenXR runtime's name (SetRuntimeName; empty until told): the OSD
    // names the setting that holds frames to half rate on it.
    std::string runtime_name;
    // Dynamic standing down for the runtime's halving: seconds until it
    // tries again (0 otherwise).
    double halving_retry_s{0.0};
    // The runtime's display times do not advance with the time that passes
    // (Varjo's after a game paused its frame loop): nothing engages and
    // frames pass straight through until they do.
    bool runtime_clock_displaced{false};
    std::uint64_t runtime_clock_displacements{0};
    bool threaded{false};        // presenting from the presenter thread
    FrameGenDepthState depth{FrameGenDepthState::kUnknown};
    // The last depth check found the game's depth the same all over in both
    // eyes (no varying cells): sent and readable, but empty or never written
    // (Star Citizen's, October 2026). The Vulkan bridge then checks when the
    // game writes it (VulkanBridge::WantDepthTimingCheck).
    bool depth_uniform{false};

    // The game's motion vectors steer the generated frames. Engine motion
    // vectors are research only so far: nothing sets this yet; the OSD and
    // the app say so once it does.
    bool motion_vectors{false};
    // Session totals for the summaries and tests.
    std::uint32_t lead_slots{0};      // refreshes between a game wait's release and its frame's refresh
    std::uint32_t lead_floor{0};      // the lowest lead known to hold this run (0: none yet)
    std::uint64_t lead_ups{0};        // steps up (late frames)
    std::uint64_t lead_downs{0};      // steps down (frames with a refresh to spare)
    std::uint64_t lead_probes{0};     // steps down after a calm while (FrameGenLeadPolicy)
    std::uint64_t lead_probes_failed{0}; // probes undone by late frames
    std::uint64_t lead_downs_undone{0};  // steps down undone by late frames within FrameGenLeadPolicy::judge
    // The lead's ceiling from the history ring (FrameGenLeadPolicy::ring_ceiling)
    // at the current multiplier, while below 4 refreshes per real frame (0:
    // none), and whether that ceiling is on.
    std::uint32_t lead_ceiling{0};
    bool lead_ceiling_on{false};
    std::uint64_t ring_short{0};         // moved refreshes whose real frame's previous images alone were replaced
    std::uint64_t ring_short_ignored{0}; // ...of those, not taken as the lead's (late, another lead or path)
    std::uint64_t ring_short_late{0};    // ...of those, found so with the presenter thread itself late
    std::uint64_t ring_short_would{0};   // the ceiling off: times it would have been lowered
    std::uint64_t lead_ring_downs{0};    // ceilings lowered a refresh
    std::uint64_t lead_ring_raises{0};   // ...raised a refresh again (frames late at it)
    std::uint64_t lead_ring_refused{0};  // second late events at the ceiling before its retry wait ran out
    std::uint64_t lead_ring_held{0};     // lowerings refused: the ring holds the lead, or late frames proved it
    std::uint64_t lead_ring_undone{0};   // lowerings undone at once: frames late at them within judge
    std::uint64_t app_frames{0};      // real frames this session
    std::uint64_t late_cpu{0};        // real frames ended after their refresh was due
    std::uint64_t late_gpu{0};        // real frames not captured on the GPU when first chosen for a refresh
    // The runtime's refresh period as kept from its waits (refresh_period_; 0 until known), and the period the
    // game's frames are timed by (GameGridLocked: the refresh period, or the multiple of it the runtime holds
    // frames to while it halves the rate). The OSD's performance row takes its budget from them, never from the
    // period the game is told.
    std::int64_t refresh_period_ns{0};
    std::int64_t grid_period_ns{0};
    // Video memory: Frame Generation's working images as allocated and the output swapchain images it made
    // (LogMemoryBudgetLocked's share), and the backend's last sample of the process's use and budget.
    std::uint64_t working_bytes{0};
    std::uint64_t output_bytes{0};
    std::optional<FrameGenMemoryBudget> memory;
    bool gpu_gating{false};           // game waits are held until its GPU catches up
    bool source_standby{false};       // sustained first-use age safety guard stood down to native passthrough
    std::uint64_t gpu_waits{0};       // game waits held for its GPU (over 0.5 ms)
    std::uint64_t gpu_wait_timeouts{0};
    std::uint64_t pauses{0};          // gaps no frame is measured or extrapolated across
    std::uint64_t unready_capture{0}; // refreshes whose real frame was not captured yet
    std::uint64_t unmeasured_copies{0}; // moved frames written as exact copies: motion not measured yet
    std::uint64_t stale_motion{0};      // moved frames moved by the previous real frame's motion instead
    std::uint64_t copies_skipped{0};  // refreshes repeating the exact copy the outputs already hold
    std::uint64_t unwritten{0};       // refreshes that could not be written
    // Refreshes whose real frame's images newer captures had replaced in the
    // backend's history: written as its exact copy, or as the frame before.
    std::uint64_t ring_exhausted{0};
    std::uint64_t analyses_timed{0};  // analyses whose GPU timing was read
    std::uint64_t analyses_late{0};   // of those, ended after their frames were needed
    // Quad views the layer composes into stereo (FrameGenQuadFrame).
    bool quad{false};                    // Frame Generation composes them itself
    std::uint64_t quad_claimed{0};       // frames Frame Generation composed
    std::uint64_t quad_declined{0};      // frames of the quad compose site the layer composed itself
    std::uint64_t quad_setups{0};        // frames the views were set up from (their releases not captured)
    std::uint64_t quad_unanalyzed{0};    // claimed frames whose motion could not be measured (not shown)
    std::uint64_t quad_write_declines{0}; // times composing stopped for a while: frames kept failing to be written
    bool quad_declining{false};          // ...and it has not resumed yet (frames pass straight through meanwhile)
    // Refreshes not submitted, nothing current to show (the runtime shows
    // its last frame again): the frame shown as it is had newer images in
    // its swapchains by then (the runtime shows a swapchain's newest), and no
    // newer frame shown as it is could take its place.
    std::uint64_t stale_skipped{0};
    // Such refreshes shown with a later frame as it is instead, past frames
    // written first (a runtime that blanks frames left open, PimaxXR 0.4.4).
    std::uint64_t stale_shown_ahead{0};
};

// What the On-Screen Display and the desktop app say about a Frame Generation
// status, in one vocabulary: On, Standby, Starting, Paused, Unavailable, Off.
struct FrameGenOsdText {
    std::string row;       // the expanded OSD's Frame Generation row
    std::string compact;   // the compact OSD's one-line status
    std::string detail;    // a second, smaller line under the row; empty for none
    // Beside the OSD's FPS counter: ON, STBY, WAIT, PAUSED, OFF or N/A (empty
    // when the session did not start with Frame Generation on).
    std::string badge;
    double shown_fps{0.0}; // frames per second the headset shows while generating; 0 otherwise
    std::string state;     // the desktop app's state: active, standby, waiting, paused, unavailable or off
    std::string reason;    // the desktop app's status line beside that state; empty for none
    // While generating: the game's data the frames actually use (depth that
    // passed its checks, not depth merely sent), for a note on the OSD's line
    // under the row, which says it in the OSD's language. The app shows depth
    // from the relay's own field.
    bool uses_depth{false};
    bool uses_motion_vectors{false};
};
// `started`: the session started with Frame Generation on.
FrameGenOsdText DescribeFrameGen(const FrameGenStatus& status, bool started);
// What to turn off on the named runtime when it holds frames to half rate
// ("turn off Smart Smoothing in Pimax Play"); empty for a runtime not known.
std::string FrameGenHalvingRemedy(std::string_view runtime);

// Emulated quad views (the layer composes XR_VARJO_quad_views into stereo):
// what happens to one frame from the layer's quad views compose site.
enum class FrameGenQuadRoute : std::uint8_t {
    kDeclined,      // the layer composes it and did not offer it
    kClaimed,       // Frame Generation composes it: the frame's primary projection holds the four source views
    kNotPresenting, // the layer composes it: no just-in-time quad presentation is running
    kUncaptured,    // the layer composes it: a view's latest release was not captured (the views are set up from it)
    kBusy,          // the layer composes it: the frame ending is not a just-in-time frame of its own
};

// Handed to EndFrame with every frame from the emulated quad compose site.
struct FrameGenQuadFrame {
    FrameGenQuadRoute route{FrameGenQuadRoute::kDeclined};
    // True when emulated quadviews composition failed and fell back to the
    // emergency 3-layer stereo split (focus, peripheral, focus): FrameGen must
    // preserve frame ownership and present the frame as-is without synthesizing
    // layer 0 over the raw split layers.
    bool split_fallback{false};
    // kClaimed: each eye's composition (views 0/1 peripheral, 2/3 focus;
    // kUncaptured too, the views are set up for it), and the composed eye
    // views as the runtime gets them (pose, fov; subImage is ignored), made
    // for this frame's own display time.
    FrameGenComposition composition;
    std::array<XrCompositionLayerProjectionView, 2> eyes{};
    // kUncaptured: the four source views (subImage as the application
    // submitted them) and their space, so the views are set up.
    std::array<XrCompositionLayerProjectionView, 4> source_views{};
    XrSpace source_space{XR_NULL_HANDLE};
};

// Interpolate's hardware-flow fallback. Tests shorten these times; the
// production thresholds leave room above the healthy 2026-10-24 flights
// (1.5% stale motion and one unready frame per 30 seconds).
struct FrameGenInterpolateFlowPolicy {
    std::chrono::milliseconds window{10000};
    std::chrono::milliseconds shader_hold{60000};
    std::chrono::milliseconds probe{10000};
    std::chrono::milliseconds hold_max{480000};
    double stale_share{0.05};
    double unready_per_30s{10.0};
    double hardware_late_share{0.25};
    std::chrono::milliseconds hardware_grace{1};
    // A late hardware analysis counts against the flow only when its real
    // frame was captured at least this long before the generated frame was
    // due: shader flow's Quality analysis takes about 0.8 ms at 4608x3748
    // (dcs-flow replays, 2026-11-20), so a frame captured later than that
    // would have been late on either flow.
    std::chrono::milliseconds capture_allowance{1};
    std::uint64_t min_generated{30};
    std::uint64_t min_hardware_samples{8};
    std::uint32_t bad_windows{2};
    // The latency budget: past budget_far times it hardware flow is left at
    // once, until the image shrinks. Less far over, only on this many
    // samples, this long into a window, and for shader_hold as above.
    double budget_far{1.75};
    std::size_t budget_samples{16};
    std::chrono::milliseconds budget_settle{2000};
};

// A profile's experimental pacing settings, as the research switches they
// stand for set them: recoverFromHalfRate pushes through a runtime's half
// rate this long (VECTORXR_FRAMEGEN_HALVING_PUSH=20), leadForLateFrames steps
// the lead up at this share of late frames (VECTORXR_FRAMEGEN_LEAD=share).
inline constexpr std::chrono::milliseconds kFrameGenHalvingPushSetting{20000};
inline constexpr double kFrameGenLeadLateShare = 0.02;

// How the lead steps back down when nothing late made it grow for a while
// (tests shorten the times). A probe takes one slot off; frames late again
// within `judge` restore it, and that lead is then the lowest known to hold:
// below it is tried only every `explore_after`, doubling after each failure
// there. A floor late frames raised above the lowest lead a probe proved is
// tried again after `explore_after`, not the doubled wait, which is for
// below the proven lead (Star Citizen on Virtual Desktop, 2026-10-14: lead 3
// held about 56 s where 2 was proven). That probe back doubles its own wait
// after each failure; the proven lead and the wait below it stay.
struct FrameGenLeadPolicy {
    std::chrono::milliseconds probe_after{5000};    // no step up this long: one slot less (a probe)
    std::chrono::milliseconds judge{3000};          // a step up this soon after a probe: it failed
    std::chrono::milliseconds explore_after{10000}; // below the lowest lead known to hold: this long, doubling...
    std::chrono::milliseconds explore_max{60000};   // ...up to this
    // Steps down for frames with a refresh to spare are judged as probes too,
    // and frames late at the lowest lead known to hold raise it a refresh
    // (above the proven one at most): below it, once frames were late there,
    // the lead is retried only after explore_after, doubling after each
    // failure (tests compare without).
    bool slack_hysteresis{true};
    // Hitches, not frames: late frames within hitch_span of the first of
    // them are one event (a hitch makes the next frames late too), and the
    // lead steps up for two events within event_window, never for one alone
    // (its refreshes show a cover frame meanwhile); a probe is still undone
    // by two late frames in the last ten. A rare hitch ratcheted the lead up
    // for every frame where two late frames in the last ten stepped it up
    // (DCS on Virtual Desktop, 2026-10-20: lead 4-7, the game told a median
    // 67 ms past the refresh it was picked for, with 0.5% of its frames
    // late, in bursts). Spare time steps it down as before (seven of the
    // last ten frames). Off by default until flown: a game that is late now
    // and then is held at a shorter lead, and GPU-aware pacing arms for its
    // late captures (TestGpuAwarePacing's pipelined MSFS-like game). On with
    // VECTORXR_FRAMEGEN_LEAD=events.
    bool hitch_events{false};
    // Research (VECTORXR_FRAMEGEN_LEAD=share[:<percent>]): above 0, the lead
    // also steps up once more than this share of the last 100 frames scored
    // at it were late, isolated late frames included, and spare time steps
    // it down only with none of them late. At 0, a profile's leadForLateFrames
    // gives kFrameGenLeadLateShare while VECTORXR_FRAMEGEN_LEAD is not set.
    double late_share{0.0};
    std::chrono::milliseconds hitch_span{250};
    std::chrono::milliseconds event_window{2000};
    // The lead's ceiling follows the history ring: once two real frames told
    // the same lead found their previous images replaced before their last
    // moved refresh (the ring a capture short there), the ceiling at that
    // multiplier is a refresh lower, and the lead with it. Never below the
    // lead the ring holds at any capture timing (FrameGenRingLeadFloor) or
    // one that frames late a refresh below it showed the game needs (a
    // lowering from it undone; not a probe or step down of the policy's that
    // a hitch failed, which says nothing of the ring). Each lowering is
    // judged as a probe is, by hitch events (hitch_span, event_window)
    // whether hitch_events is on or not: two late events at it, the first
    // within judge, put it back at once and keep that lead for explore_max.
    // A lone hitch no lead cures leaves it (frame after frame late at a lead
    // too short is a second event a hitch_span on). One that comes as the
    // policy's own calm probe is already due (within 100 ms) is that probe,
    // so the policy keeps what it showed; any other is a trial of its own,
    // the policy's floors and calm time put back when it is undone. None
    // comes while a probe or step down is judged (the policy is bringing the
    // lead down itself). After that, raised a refresh again by two late
    // events at it, once its retry wait has run out. A lead the ring
    // cannot hold moves nothing: DCS on
    // Virtual Desktop (Pierpaolo, 2026-10-20) ran at lead 8 with 198
    // refreshes in 30 s finding their frame's images replaced, where MSFS
    // 2024 (2026-10-19) needs leads of 7-8 and its ring holds them (none).
    // On in the 20-lead exploration branch until flown;
    // VECTORXR_FRAMEGEN_LEAD_CEILING=off for the control arm.
    bool ring_ceiling{true};
    // Tests only, never read from the environment: the lead starts here and
    // UpdateLeadLocked makes no moves (the caps still clamp it).
    std::uint32_t pinned_lead{0};
};

// Frame Generation pacing for one OpenXR session.
//
// While engaged at multiplier N, every application frame owns N runtime
// frames. The app's xrWaitFrame takes the runtime's slot k but reports slot
// k + N - 1 with an N-fold period, so the app renders for the time its frame
// is really shown. Inside the app's xrEndFrame the presenter submits slots k
// to k + N - 2 with generated frames (interpolated between the previous and
// newest real frames, or extrapolated past the previous real frame), each
// after one extra runtime wait/begin, then slot k + N - 1 with the app's own
// layers. The app is thereby held at 1/N of the runtime rate. Consecutive
// submissions are kept most of a refresh apart for runtimes that do not
// pace xrWaitFrame themselves.
//
// Runtime frame calls must never overlap, so a wait arriving while an engaged
// frame is in progress is held until that frame has ended. An engaged frame
// whose end has not started yet can instead be demoted to a single
// submission after a bounded hold when another thread waits. When the thread
// that ends frames waits again before ending its own, that frame never holds
// the wait: if a frame is then begun over it, the app abandoned it (OpenXR
// discards it) and it is dropped; if the app ends it after all (a wait may
// return before the previous frame's end), it is demoted then. OpenComposite
// abandons frames whenever a game asks for poses twice.
//
// That inline cycle holds the application's frame thread for the generated
// slots, so a game whose frame takes longer than the runtime's lead time, or
// that waits for its next frame before ending the current one (MSFS), loses
// frame rate instead of gaining it. Where the graphics queue is free-threaded
// (Direct3D 12) and the mode is Extrapolate, a presenter thread instead owns
// the runtime frame loop: one runtime wait/begin/end per refresh, filled with
// extrapolated frames, while the application's waits are paced to every Nth
// refresh without reaching the runtime. Each real frame is submitted, from
// its own xrEndFrame, in the first slot at or after the one it was predicted
// for; the frames generated from it fill the slots until the next one.
class FrameGenPresenter {
  public:
    using GpuFactory = std::function<std::unique_ptr<FrameGenGpu>(const void*, std::string&)>;

    ~FrameGenPresenter();

    // Latches Frame Generation for the session. A failure leaves the
    // presenter Unavailable (it then never engages, and Turbo may run).
    void Start(XrSession session, const void* binding_chain, const FrameGenSwapchainDispatch& dispatch,
               Logger* logger, std::mutex* queue_mutex, GpuFactory factory = CreateFrameGenGpu);
    void Stop();
    // At every session's start, Frame Generation on or off: GPU work an
    // earlier session's teardown found unfinished went with that session's
    // swapchains, so a later session's swapchains are never kept for it.
    void BeginSession();
    // At each xrBeginSession the runtime accepted: the view configuration
    // the runtime's session was begun on (the game's, or stereo where the
    // layer emulates quad views). The eye probe (research) locates the
    // runtime's views in it: xrLocateViews takes the session's own, and a
    // session begun on quad views natively (Varjo) has four. Stereo until
    // the layer says otherwise.
    void SetRuntimeViewConfiguration(XrViewConfigurationType type);
    // The runtime shows a blank refresh for a frame begun and never ended
    // (PimaxXR 0.4.4 and earlier: its submission thread completes the PVR
    // frame left out with one disabled layer, then waits a refresh more), so
    // the presenter thread never leaves one open where anything consistent
    // can be shown: the frame shown as it is nearest after the last, even
    // past frames it writes, rather than nothing. Off unless the layer says.
    void SetRuntimeBlanksOpenFrames(bool blanks);
    // Started with a working GPU backend; such a session keeps frame pacing
    // away from Turbo even while toggled off, so toggling never races Turbo.
    bool OwnsPacing() const;
    bool Started() const;
    // Over-prediction dampening: the time the head is located at for a
    // frame told the display time `time` (FrameGenPoseTimes). The same
    // answer each time a display time is asked, from any thread; `time`
    // itself with the setting at 0, for a frame not engaged, and for times
    // far from any frame told. Takes no lock another call holds.
    XrTime PoseTimeFor(XrTime time) const;

    void Configure(const FrameGenResolvedSettings& settings);
    // Sharpening & Color's color values (FrameGenTuning::color) for the eyes
    // composed from quad views analysed from now on (the layer's pass does
    // not process the four views Frame Generation claims); inactive leaves
    // them as they are. Frames of stereo views never get it here: the layer
    // processed their images before Frame Generation captured them.
    void SetOutputColor(const FrameGenColor& color);
    // Settings can turn a running session off (frames pass through) and back
    // on; only starting Frame Generation needs a new session.
    void SetConfigured(bool enabled);
    // The game's Direct3D 11 device's lock, in the game's own Direct3D 11
    // session (none otherwise): the backend's work on the game's immediate
    // context waits for it before the presenter's locks (GameContextLock).
    // Captures at a release are made under the layer's locks, which take it
    // first themselves. Outlives the session it is set for.
    void SetGameContextLock(GameContextLock* lock);
    // Steady renderable frames and session age required before engaging.
    void SetEngagementPolicy(std::uint32_t steady_frames, std::chrono::milliseconds minimum_session_age);
    // How long the video memory budget must have room for another set of
    // output images before a lowered ceiling rises again (tests shorten it).
    void SetMemoryRecoveryDelay(std::chrono::milliseconds delay);
    // Timing of the automatic multiplier (tests shorten it): how long a change
    // settles before it is judged, how long the app must hold its cadence
    // before probing one step down, how long a probe must hold, and the first
    // wait between probes (doubling after each failed probe).
    void SetAutoPolicy(std::chrono::milliseconds settle, std::chrono::milliseconds steady,
                       std::chrono::milliseconds probe_confirm, std::chrono::milliseconds probe_backoff);
    // Auto's further rules (tests set them; Start reads their switches).
    void SetAutoRules(const FrameGenAutoRules& rules);
    // When Dynamic engages, stands down and probes (tests shorten it).
    void SetDynamicPolicy(const FrameGenDynamicPolicy& policy);
    // When the lead steps back down (tests shorten it).
    void SetLeadPolicy(const FrameGenLeadPolicy& policy);
    // How often the session summary is logged (tests shorten it).
    void SetSummaryInterval(std::chrono::milliseconds interval);
    // How long the runtime must hold the frames the presenter thread presents
    // to half its refresh rate (or less) before that is reported, and Dynamic
    // stands down for it; while it is reported, the presenter thread's waits
    // decide again a quarter of it after they start (tests shorten it).
    void SetHalvingWindow(std::chrono::milliseconds window);
    // VECTORXR_FRAMEGEN_HALVING_PUSH as Start reads it (tests set it after).
    void SetHalvingPush(std::chrono::milliseconds push);
    // The OpenXR runtime's name, for what the OSD tells the user to change
    // when the runtime holds frames to half rate (FrameGenStatus::runtime_name).
    void SetRuntimeName(std::string name);
    // Quad views: how long the layer composes them after frames kept failing
    // to be written, doubling up to `longest` (tests shorten it).
    void SetQuadDecline(std::chrono::milliseconds first, std::chrono::milliseconds longest);
    // Compatibility override for older experiments and tests: force
    // Dynamic Interpolate to shader. Production uses interpolate_flow;
    // without this override hardware is honored with automatic fallback.
    void SetInterpolateOnShaders(bool on);
    // Automatic flow fallback/probe timing (tests may shorten it).
    void SetInterpolateFlowPolicy(const FrameGenInterpolateFlowPolicy& policy);
    // Delay before a paused session retries by itself, and how often; the
    // attempts are restored once the last retry has held this long without
    // another pause.
    void SetRetryPolicy(std::chrono::milliseconds delay, std::uint32_t attempts,
                        std::chrono::milliseconds restore_after = std::chrono::minutes(5));
    // In-session A/B toggle; also retries after a pause. Returns the new
    // user-enabled state.
    bool Toggle();
    // Session state changes (begin/end session) drop frames in flight and
    // history continuity. False when the presenter thread did not stop
    // within the teardown wait (it is inside a runtime call): nothing was
    // reset, and the thread is left stopping.
    // `clear_clock_floor`: when false (before next_end_session_ succeeds),
    // keeps last_returned_time_ and last_target_time_ so a refused
    // xrEndSession followed by continued play preserves predictedDisplayTime
    // monotonicity (audit 2.19b); call ClearDisplayTimeFloor() once
    // next_end_session_ succeeds.
    bool ResetFrames(bool clear_clock_floor = true);
    void ClearDisplayTimeFloor();
    // Signals that the runtime session is ending (or has ended): a presenter
    // thread still parked inside a runtime call must exit without issuing any
    // further runtime calls once released.
    void MarkSessionEnding();
    // Clears the session-ending gate when a session begins cleanly and no
    // previous presenter thread still owns the runtime.
    void MarkSessionActive();
    // Teardown never waits on the presenter thread for long: how long it
    // waits for the thread to stop, or for a lock the thread holds over a
    // runtime call (VECTORXR_FRAMEGEN_TEARDOWN_WAIT_MS; tests shorten it).
    void SetTeardownWait(std::chrono::milliseconds wait);
    std::chrono::milliseconds TeardownWait() const;
    // Stops the presenter thread within the teardown wait. False when it is
    // still inside a runtime call: it is left stopping (a runtime may hold
    // a wait until its session ends; ending it lets the thread go).
    bool StopPresenter();
    // A presenter thread that never left a runtime call is left behind at a
    // session's teardown: detached, with everything it uses (its GPU work,
    // output images, the runtime's session) kept for the process's exit.
    // Frame Generation stays off for the rest of the process.
    void AbandonPresenter();
    bool PresenterAbandoned() const;
    // What the presenter thread is doing, and the runtime call it is in and
    // for how long, read without locks: for logs while a teardown waits.
    std::string PresenterActivity() const;
    // The layer ended an application frame without forwarding it.
    void AbandonFrame(XrTime display_time);

    XrSwapchainUsageFlags SourceUsage(const XrSwapchainCreateInfo& info) const;
    // `usage` is what the swapchain was actually created with; a source
    // without the backend's capture usage is never copied.
    void TrackSwapchain(XrSwapchain swapchain, std::int64_t format, std::uint32_t sample_count,
                        XrSwapchainUsageFlags usage);
    // False when the GPU did not finish its work in time: work recorded by
    // the layer may still use the swapchain's images.
    bool ForgetSwapchain(XrSwapchain swapchain);
    // Call before forwarding xrDestroySpace: nothing the presenter thread
    // repeats may refer to the space afterwards. False when its submission
    // in flight may still name it (a runtime call past the teardown wait):
    // the space must then be kept, for the runtime to free with the session.
    bool ForgetSpace(XrSpace space);
    // The application acquired an image: its own until NoteRelease, in a
    // state of its own (a motion vector image so held is never read). Not a
    // bridged swapchain's: its runtime images are the bridge's.
    void NoteAcquire(XrSwapchain swapchain, std::uint32_t image_index);
    void NoteRelease(XrSwapchain swapchain, std::uint32_t image_index);
    // Call before forwarding a release: captures the image into history while
    // the application still owns it. With VECTORXR_FRAMEGEN_ENGINE_MV=census,
    // a view's depth release also takes the early census of its motion
    // vector images (named by the last frame's record); with =capture, a game
    // releasing its motion vector images (the specification's way) has them
    // captured here, with the released index (motion_targets_).
    void CaptureOnRelease(XrSwapchain swapchain, std::uint32_t image_index);
    // Engine motion vectors (XR_FB_space_warp, XR_EXT_frame_synthesis): in
    // xrEndFrame, under the layer's lock, every frame while the layer takes
    // the structures over: the frame's record (no views when the frame
    // carried none), kept with the frame before's. A Direct3D 11-bridged
    // session's records are dropped (no depth to read them with), as are a
    // Vulkan-bridged session's with VECTORXR_FRAMEGEN_ENGINE_BRIDGE=0. A
    // Vulkan-bridged session's runtime images get the game's vectors only by
    // the bridge's copy, at a release the layer hands over inside xrEndFrame:
    // its record comes once they were handed over (its frame's releases
    // then), and its vectors are read from 3 s after the game last made a
    // swapchain (Star Citizen churns them at its world entry). True when they
    // are read then: the layer has the bridge give their images back at each
    // release (VulkanBridge::MarkMotion); false (within the settle time, once
    // the validator disabled them, or with none read in the session), the
    // layer has it stop (VulkanBridge::UnmarkMotion).
    bool NoteEngineMotion(FrameGenEngineMotionFrame frame, FrameGenEngineBridge bridge = FrameGenEngineBridge::kNone);
    // ...then, once the frame's bridged releases were handed over: with
    // VECTORXR_FRAMEGEN_ENGINE_MV=census and while frames are generated, its
    // motion vector images are read where the game left them (it may never
    // release them): their census (FrameGenGpu::CaptureMotion). With
    // =capture the image the frame's vectors are in is captured as well, for
    // the views not captured at their release. A Vulkan-bridged session's
    // are read here only where `hand_over` copied them into the runtime's
    // images first (VECTORXR_FRAMEGEN_ENGINE_BRIDGE=end).
    void CaptureEngineMotion(const FrameGenMotionHandOver& hand_over = {});

    XrResult WaitFrame(XrSession session, const XrFrameWaitInfo* info, XrFrameState* state, const FrameGenRuntimeCalls& calls);
    XrResult BeginFrame(XrSession session, const XrFrameBeginInfo* info, const FrameGenRuntimeCalls& calls);
    // `quad`: the frame came from the layer's emulated quad views compose
    // site (every such frame has one); a kClaimed frame's primary projection
    // holds the four source views and never reaches the runtime as it is.
    // `rendered_views`: optional pre-restore (pre-reverse_delta / pre-Depth-anchor)
    // view geometries for the primary projection layer so synthesis & motion
    // history operate on true rendered geometry while the runtime still receives
    // restored submission poses/FOVs.
    XrResult EndFrame(XrSession session, const XrFrameEndInfo* info, const FrameGenRuntimeCalls& calls,
                      const FrameGenQuadFrame* quad = nullptr,
                      std::span<const FrameGenViewGeometry> rendered_views = {});
    // In xrEndFrame, under the layer's lock, with the four-view projection
    // the layer would submit (views 0/1 peripheral, 2/3 focus; poses times
    // the Pivot reverse delta; fov the compositor's): records the four views
    // as capture targets and, when Frame Generation composes this frame,
    // claims it (it must then reach EndFrame with kClaimed, or AbandonFrame).
    FrameGenQuadRoute ClaimQuadFrame(const XrCompositionLayerProjection& source);

    FrameGenStatus Status() const;
    // The session's frame-by-frame trace (FrameGenTrace), for the layer's
    // own frame calls; it records only while debug logging is on.
    FrameGenTrace& Trace() { return trace_; }
    // The trace records the game's swapchain acquires and releases only while
    // frames are generated or about to be (when releases are captured): while
    // Frame Generation stands by or is off they are every image of every
    // frame and tell nothing about it.
    bool TracesSwapchainCalls() const;
    // The log level changed: a started session's trace follows debug logging
    // (a session starts with it as the level is then).
    void SetTraceEnabled(bool enabled);
    // The runtime shows only images of Frame Generation's own (just in time,
    // once its first frame is written): the game's are captured, never shown.
    bool ShowsOwnImagesOnly() const;
    // A research switch of this session came from
    // %LOCALAPPDATA%\VectorXR\framegen-research.txt (ReadResearchSwitch): the
    // OSD says so, as such switches are easily left on.
    bool ResearchFileInUse() const;
    // Research (VECTORXR_FRAMEGEN_DEPTH_BRIDGE_PROBE=1, read at Start with the
    // session's other research switches): the Vulkan bridge's depth probe
    // (VulkanBridge::SetDepthProbe), which the layer turns on.
    bool DepthBridgeProbe() const;
    // Frame Generation captures the images of `swapchain` (a primary
    // projection's color or depth).
    bool CapturesFrom(XrSwapchain swapchain) const;
    // DescribeFrameGen of the current status, and its parts.
    FrameGenOsdText OsdDescription() const;
    std::string OsdText() const;
    std::string CompactOsdText() const;
    // A second OSD line under OsdText (a hint the player can act on), or empty.
    std::string OsdDetailText() const;

  private:
    // Holds a presenter thread "in the runtime" for the layer's teardown tests.
    friend class TurboFrameTestPeer;
    // Reads the engine motion records the layer hands over (its probe tests).
    friend class SpaceWarpProbeTestPeer;
    // Tells frames their pose times without a session (the layer's
    // over-prediction dampening tests).
    friend class PredictionDampeningTestPeer;
    // Drives the lead policy and the history ring's ceiling frame by frame,
    // without a presenter thread, for the presenter tests.
    friend class FrameGenLeadTestPeer;
    friend class FrameGenFlowTestPeer;
    friend class FrameGenContinuousTestPeer;
    struct SwapchainRecord {
        std::int64_t format{0};
        std::uint32_t sample_count{1};
        bool capturable{true};
        bool depth{false};            // a depth swapchain
        bool depth_capturable{false}; // created with the usage depth capture needs
        std::optional<std::uint32_t> released;
        std::uint64_t releases{0}; // images released so far
        std::uint32_t acquired{0}; // the images (bits) acquired and not released yet (NoteAcquire)
        std::uint64_t captured_releases{0}; // `releases` when its latest color capture was submitted
        // Named as a frame's motion vectors (NoteEngineMotion): never a
        // color image, whatever its format.
        bool motion{false};
    };

    // What each output swapchain holds, readable from release threads.
    struct OutputKinds {
        bool valid{false};
        FrameGenOutputKind requested{FrameGenOutputKind::kSrgb8};
        FrameGenOutputKind kind{FrameGenOutputKind::kSrgb8};
    };

    struct PendingFrame {
        XrTime app_time{0};
        // The time its head pose is located at (over-prediction dampening,
        // NotePoseTimeLocked): app_time unless dampened; 0, not known.
        XrTime pose_time{0};
        // The display time the game ended the frame with (Generate: its
        // engine motion record's; 0 where Generate is not called).
        XrTime end_time{0};
        XrTime slot_time{0};
        XrDuration period{0};
        // Passed straight through: `period` is a multiple of the refresh
        // period that only echoed the game's own frame interval, the runtime
        // holding nothing back (NoteRuntimeHalvingLocked).
        bool period_echoed{false};
        bool should_render{false};
        bool begun{false};
        bool engaged{false};
        bool demoted{false}; // falls back to one submission in slot k
        bool claimed{false}; // its end has started (engaged: it will run its extra frames)
        // Begun, and its thread waited again before ending it: abandoned if a
        // frame begins over it, else demoted once it ends (SupersedeOwnFramesLocked).
        bool superseded{false};
        bool demotion_owed{false}; // superseded while engaged: counted if it ends after all
        std::thread::id begin_thread; // the thread that began it
        std::uint32_t multiplier{2};
        XrDuration reported_period{0}; // the period the app was given
        std::uint64_t sequence{0};
        std::chrono::steady_clock::time_point wait_return{};
        // Presenter thread: when the runtime releases the waits of the slot
        // the real frame is shown in and of the first generated frame's
        // slot ({} when unknown), for the GPU timing in the summary.
        std::chrono::steady_clock::time_point real_due{};
        std::chrono::steady_clock::time_point generated_due{};
        std::chrono::steady_clock::time_point grant{};
        std::uint32_t lead{0};
        std::uint32_t deadline_lead{0};
        bool moved_first{false};
        bool spare{false}; // the last fraction is a spare (FrameGenTuning::spare)
    };

    struct ViewRecord {
        FrameGenExtent extent;
        FrameGenViewGeometry geometry;
    };

    struct RealFrame {
        bool valid{false};
        std::uint64_t sequence{0};
        // The frame's own sequence: `sequence` steps over the abandoned
        // frames after it (BridgeAbandonedLocked), this one does not.
        std::uint64_t generated_sequence{0};
        XrTime display_time{0};
        // The time its eyes were located at (PendingFrame::pose_time; 0, not
        // known): what the eyes' velocity is measured over.
        XrTime pose_time{0};
        XrTime before_pose_time{0}; // as before_time
        XrDuration interval{0}; // since the real frame before it, 0 when not continuous
        XrSpace space{XR_NULL_HANDLE};
        std::vector<ViewRecord> views;
        // The real frame before it (when continuous): its display time and
        // its views' eye positions, for predictors that look further back
        // (VECTORXR_FRAMEGEN_SYNTH_EYE).
        XrTime before_time{0};
        std::vector<std::array<float, 3>> before_positions;
    };

    struct Output {
        XrSwapchain swapchain{XR_NULL_HANDLE};
        FrameGenExtent extent; // the whole image: with edge fill, the frame and its margins
        FrameGenEdgeMargins margins;
        std::int64_t format{0};
        FrameGenOutputKind requested{FrameGenOutputKind::kSrgb8}; // what the source asked for
        FrameGenOutputKind kind{FrameGenOutputKind::kSrgb8};      // what the swapchain format holds
        bool acquired{false};
        bool waited{false};
        std::uint32_t index{0};
        std::uint32_t image_count{0};
    };

    // Generated projection views waiting for their slots (extrapolation),
    // one set of views per generated frame.
    struct Generated {
        bool valid{false};
        XrSpace space{XR_NULL_HANDLE};
        XrCompositionLayerFlags flags{0};
        std::vector<std::vector<XrCompositionLayerProjectionView>> sets;
        // Per set: an exact copy of the real frame it came from (its own pose
        // and image), which alone may carry that frame's depth chain.
        std::vector<std::uint8_t> exact;
        // Changes whenever the sets are replaced (distinct-frame counting).
        std::uint64_t generation{0};
        // The display time each set was made for (presenter thread).
        std::vector<XrTime> targets;
        // Interpolated between the previous real frame and the newest one,
        // ending with the newest real frame's own copy.
        bool interpolated{false};
    };

    // A deep copy of a frame's composition layers that outlives the app's
    // xrEndFrame, for slots the presenter thread fills between real frames.
    struct FrameCopy {
        struct Layer {
            struct Extension {
                XrStructureType type{XR_TYPE_UNKNOWN};
                XrCompositionLayerColorScaleBiasKHR color{};
                XrCompositionLayerAlphaBlendFB blend{};
            };
            XrStructureType type{XR_TYPE_UNKNOWN};
            // Value-only composition metadata, owned in chain order. As for
            // depth, BuildFrame relinks the pointers before every submission;
            // never read a stored copy's next pointers anywhere else.
            std::vector<Extension> extensions;
            XrCompositionLayerProjection projection{};
            std::vector<XrCompositionLayerProjectionView> views;
            // Empty for projections without depth; otherwise one entry per source view.
            std::vector<std::optional<XrCompositionLayerDepthInfoKHR>> depth;
            // The depth swapchains' SwapchainRecord::releases when copied.
            std::vector<std::uint64_t> depth_releases;
            // Per view, its color swapchain's SwapchainRecord::releases when
            // copied (for frames shown as they are).
            std::vector<std::uint64_t> color_releases;
            XrCompositionLayerQuad quad{};
            XrCompositionLayerCylinderKHR cylinder{};
            XrCompositionLayerEquirectKHR equirect{};
            XrCompositionLayerEquirect2KHR equirect2{};
            XrCompositionLayerCubeKHR cube{};
        };
        bool valid{false};
        bool has_projection{false};
        bool projection_stale{false}; // its swapchain was destroyed: never repeat it
        // Its primary projection holds a claimed quad frame's four source
        // views: shown only through generated (composed) views.
        bool quad{false};
        std::uint32_t projection_index{0};
        XrEnvironmentBlendMode blend_mode{XR_ENVIRONMENT_BLEND_MODE_OPAQUE};
        std::vector<Layer> layers;
    };

    // Just-in-time presentation: a real frame generated frames are written
    // from on the presenter thread, right before the refreshes showing them.
    struct JitFrame {
        std::uint64_t id{0};       // ThreadedFrame::id
        std::uint64_t analyzed{0}; // FrameGenExecuteResult::frame
        XrTime time{0};            // the display time it was rendered for
        XrTime previous_time{0};   // the real frame before's, when continuous (0: shown unchanged only)
        // The real frame analyzed right before it, when continuous (0: none):
        // its motion moves this frame while this one's is still measured
        // (FrameGenGpu::SynthesizeStale).
        std::uint64_t previous_analyzed{0};
        // Research only: accepting completed hardware vectors can be delayed
        // without holding GPU work, changing fences, or sleeping any thread.
        std::chrono::steady_clock::time_point motion_not_before{};
        std::chrono::steady_clock::time_point previous_motion_not_before{};
        FrameCopy copy;            // its layers; the primary projection's views are its own
        std::vector<FrameGenOutputKind> kinds;       // per view
        std::vector<std::array<float, 3>> velocity; // per view (Analysis::velocity)
        bool depth{false};                          // Analysis::depth
        // How many of its intervals it may be moved past itself: the engine
        // motion map's reach where its analysis merged the game's vectors into
        // every view (stage 7, FrameGenTuning::engine_reach), else one.
        float reach{1.0f};
        // Its lead sample (UpdateLeadLocked), taken when a refresh first
        // chooses it: on time only if its game frame had reached the GPU.
        std::uint32_t lead{0};
        // The lead that actually fixed `needed` (in JIT interpolation between
        // A and B, A's lead fixes B's first-interpolation slot A.target + P).
        std::uint32_t deadline_lead{0};
        std::uint32_t multiplier{2};
        XrTime needed{0};                // the refresh it is first needed for
        std::chrono::steady_clock::time_point grant{}; // wait grant time (E4 readiness & sustained-age guard)
        std::optional<double> slack_ms;  // how much later its end could have come
        std::uint64_t capture_mark{0};   // FrameGenGpu::CaptureMark covering its views' captures
        bool captured_early{false};      // captured a refresh or more before it was needed
        // Kept while the refresh it is first needed for was still to come: a
        // refresh passing over it then missed it, not the frame its refresh.
        bool ahead{false};
        bool scored{false};
        // Quad views: the claimed frame's composition and eye views (its
        // analyzed views are the four source views); null on the canvas path.
        std::shared_ptr<const FrameGenQuadFrame> quad;
        // A frame the layer composed itself while Frame Generation composes
        // quad views: shown in its own refresh as it is, nothing written.
        bool as_is{false};
    };

    // An application frame the presenter thread presents.
    struct ThreadedFrame {
        std::uint64_t id{0};
        XrTime predicted{0};           // the display time returned to the app
        XrTime pose_time{0};           // the time its head pose is located at (PendingFrame::pose_time)
        XrTime target_time{0};         // the display time of target_slot
        XrDuration reported_period{0}; // the period returned to the app
        std::uint64_t target_slot{0};  // the slot the frame is predicted to reach
        // The first slot it fills: target_slot, or when interpolating the
        // first of the multiplier - 1 slots before it, which show frames
        // generated between the previous real frame and this one.
        std::uint64_t first_slot{0};
        XrTime first_time{0};
        bool interpolate{false};
        bool jit{false};               // presented just in time (jit_ when it was waited)
        bool continuous{false};        // stamped on the continuous XR clock (Continuous-Time Dynamic)
        std::uint32_t multiplier{2};
        std::uint32_t lead{0};         // refreshes between its release and target_slot
        bool begun{false};
        bool claimed{false}; // its end has started
        bool superseded{false}; // as PendingFrame::superseded
        std::thread::id begin_thread; // the thread that began it
        bool quad{false};    // claimed by ClaimQuadFrame: Frame Generation composes its quad views
        std::uint64_t capture_mark{0}; // last_capture_mark_ at its begin: the captures released before it
        std::chrono::steady_clock::time_point wait_return{};
    };

    struct SlotRequest {
        std::uint64_t frame_id{0};
        std::uint64_t earliest_slot{0};
    };

    struct SlotOffer {
        std::uint64_t frame_id{0};
        std::uint64_t slot{0};
        XrTime time{0};
        bool should_render{true};
    };

    // A projection view's source region, captured when its swapchain releases.
    struct CaptureTarget {
        XrSwapchain swapchain{XR_NULL_HANDLE};
        std::uint32_t array_index{0};
        XrRect2Di rect{};
        std::size_t view{0};
        // A view's depth image (XrCompositionLayerDepthInfoKHR) rather than
        // its color image.
        bool depth{false};
        FrameGenDepthEncoding encoding;
        FrameGenExtent color_extent; // the color view the depth (or the motion vectors) belong to
        // A view's motion vector image (stage 2: motion_targets_ only).
        bool motion{false};
    };

    // Quad views: a view's latest color capture (CaptureOnRelease), as the
    // backend's Execute matches its source against it.
    struct QuadCapture {
        bool ok{false}; // the capture was submitted
        XrSwapchain swapchain{XR_NULL_HANDLE};
        std::uint32_t image_index{0};
        std::uint32_t array_index{0};
        XrRect2Di rect{};
        std::uint64_t releases{0}; // the swapchain's SwapchainRecord::releases it captured
    };

    // An output image per output index: its extent and what it holds.
    struct OutputSpec {
        FrameGenExtent extent; // the frame's (the image adds `margins`)
        FrameGenOutputKind kind{FrameGenOutputKind::kSrgb8};
        FrameGenEdgeMargins margins; // edge fill (EdgeMarginsLocked)
    };
    // Edge fill: the margins of the output image for a frame of `extent`
    // seen with `fov` (none while the setting is off or the backend cannot
    // fill them: FrameGenGpu::SupportsEdgeFill).
    FrameGenEdgeMargins EdgeMarginsLocked(const XrFovf& fov, FrameGenExtent extent) const;
    // An output image's region and where its frame starts in it.
    static FrameGenImage OutputImage(const Output& output);
    // A view shown from `output`: its image, and with edge fill its field of
    // view widened across the margins; unless the backend did not draw them
    // (`filled` false: FrameGenGpu::EdgesFilled), then the frame's own region
    // with the game's field of view.
    static void ShowOutput(XrCompositionLayerProjectionView& view, const Output& output, bool filled);

    bool WantsEngagementLocked() const;
    // Frames are generated or about to be: the game's releases are captured.
    bool CapturingLocked() const;
    // The state while no frame is engaged: off when turned off, else waiting.
    FrameGenState IdleStateLocked() const;
    bool RunnableLocked() const;
    std::uint32_t EffectiveMultiplierLocked() const;
    // Dynamic in effect: chosen, and the presenter thread extrapolates.
    bool DynamicLocked() const;
    // Continuous-Time Dynamic in effect: JIT threaded Dynamic + Interpolate.
    bool ContinuousDynamicLocked() const;
    // Exact-copy snap tolerance for Continuous-Time Dynamic (~1.4 ms at 90 Hz).
    static XrDuration ContinuousSnapNs(XrDuration period);
    // Dynamic: refreshes per real frame, smoothed and rounded (2-4).
    std::uint32_t DynamicSlotsLocked() const;
    // Dynamic: generated frames (sets of output images) one real frame may use.
    std::uint32_t DynamicSetCapLocked() const;
    // A game frame ended at `now`: Dynamic's and Auto's judgement of it (Auto's
    // decided by auto_). `renderable`: the frame ended with a projection layer.
    void UpdateAutoLocked(std::chrono::steady_clock::time_point now, const std::optional<PendingFrame>& frame,
                          bool started_late = false, bool renderable = true);
    // Auto, presenting from its own thread: the game's work per frame as
    // measured while it is held at the multiplier (FrameGenAutoLoad::Of).
    using AutoLoad = FrameGenAutoLoad;
    AutoLoad AutoLoadLocked(std::size_t samples = 8) const;
    // Dynamic: standing by, engages once the game runs below the refresh
    // rate; engaged, the game keeps its own rate (generated frames fill the
    // refreshes it misses) and Dynamic stands down when Frame Generation
    // does not pay (the benefit guard, or the runtime halving the frame
    // rate) or to probe whether the game holds the rate alone. `period`: the
    // refresh period.
    void UpdateDynamicLocked(std::chrono::steady_clock::time_point now, XrDuration period);
    // The push through a runtime's half rate in force: the switch's (or
    // SetHalvingPush's) where set, else the profile's recoverFromHalfRate.
    std::chrono::milliseconds HalvingPushLocked() const;
    // FrameGenLeadPolicy::late_share in force: the policy's where above 0
    // (the switch, or SetLeadPolicy), else the profile's leadForLateFrames
    // while VECTORXR_FRAMEGEN_LEAD is not set.
    double LeadLateShareLocked() const;
    void DynamicEngageLocked(std::chrono::steady_clock::time_point now, double rate, double refresh);
    // With check_engaged_fps (the game's rate engaged, (e)), it stands by
    // without a hold while the game's rate standing by decides.
    void DynamicStandDownLocked(std::chrono::steady_clock::time_point now, const std::string& reason, bool probe,
                                std::optional<double> check_engaged_fps = std::nullopt);
    // Turned back on (toggled, configured, retried after a pause): Dynamic
    // stands by again and judges the game's rate afresh.
    void DynamicReenableLocked(std::chrono::steady_clock::time_point now);
    // Auto starts as a session does when Frame Generation is turned on
    // again (its binding, or the app): full rate, the first back-off, no
    // probe pending. The video memory ceiling stays.
    void AutoReenableLocked();
    // Seconds standing by this session (Dynamic).
    double StandbySecondsLocked(std::chrono::steady_clock::time_point now) const;
    // ", dynamic=standby (reason)" or engaged for summaries; empty unless Dynamic.
    std::string DynamicSummaryLocked() const;
    // A gap between real frames nothing is measured or extrapolated across:
    // relative to the game's own pace (hitches are not pauses), and never
    // more than a second (loading stalls always are).
    XrDuration PauseLimitLocked() const;
    // A real frame ended (wall clock): the game's smoothed frame interval,
    // pauses left out.
    void NoteRealEndLocked(std::chrono::steady_clock::time_point end);
    void NotePauseLocked(XrDuration gap);
    void MaybeRetryLocked();
    void PauseLocked(const std::string& reason);
    void UnavailableLocked(const std::string& reason);
    void SetStateLocked(FrameGenState state, const std::string& reason);
    void RecordCaptureTargetsLocked(const XrCompositionLayerProjection& projection);
    std::optional<FrameGenOutputKind> OutputKindLocked(std::size_t view, std::int64_t source_format) const;

    // Quad views: Frame Generation can compose them (just in time, from its
    // presenter thread, with a backend that composes).
    bool QuadCapableLocked() const;
    // The four source views are the capture targets (not the layer's
    // composed views): while presenting quad views, or for a frame of the
    // quad compose site Frame Generation could compose.
    bool QuadTargetsLocked(const FrameGenQuadFrame* quad) const;
    void RecordQuadCaptureTargetsLocked(const XrCompositionLayerProjection& source);
    // Every source view's latest release was captured, as Execute will look
    // for it (QuadCapture).
    bool QuadCapturedLocked(const XrCompositionLayerProjection& source) const;
    // An application frame ends: counts its quad route, and restarts the
    // presenter thread when frames now want the other composition.
    void NoteQuadEndLocked(const FrameGenQuadFrame* quad, bool projection);
    // Writing composed frames kept failing: the layer composes quad views
    // for a while (ClaimQuadFrame declines).
    void DeclineQuadLocked(std::chrono::steady_clock::time_point now, const std::string& error);
    // ...and that while is not over: nothing engages, and the layer's
    // composed frames pass straight through to the runtime at full rate.
    bool QuadDeclinedLocked() const;

    XrResult SubmitAt(XrSession session, const XrFrameEndInfo& info, XrTime time, const FrameGenRuntimeCalls& calls);
    // A runtime wait returned with this period at `now`: the refresh period
    // follows a shorter (or about the same) period at once, never one about
    // two to five times it, and another longer one only once the periods
    // reported have agreed with it for a while (kRefreshChangeAfter).
    void NoteRuntimePeriodLocked(XrDuration period, std::chrono::steady_clock::time_point now);
    // A presenter-thread runtime wait (`presenter`) or, passing frames
    // through, one of the game's: whether the runtime held it a refresh or
    // more past the one asked for or reported a multiple of the refresh
    // period (it halves the frame rate, or cuts it to a third or a quarter),
    // over halving_window_ (while halving is reported, a quarter of it from
    // when the presenter thread's waits start). A wait asked for late shows
    // that only when the runtime reported a multiple and still blocked it;
    // one it reported a multiple for and released at once, for a display
    // time off the refresh grid (the period echoing its caller's own
    // interval), was not held, and any other says nothing. Only the
    // presenter thread's waits report halving; the game's own can clear it
    // (they may also wait for the game's frame before, as MSFS's do).
    // Returns whether this wait's period was such an echo.
    bool NoteRuntimeHalvingLocked(std::chrono::steady_clock::time_point called,
                                  std::chrono::steady_clock::time_point returned, XrTime display_time,
                                  XrDuration period, bool presenter);
    void NotePhaseLocked(std::chrono::steady_clock::time_point called, std::chrono::steady_clock::time_point returned,
                         XrTime display_time, XrDuration period);
    // A runtime wait returned for `display_time` (any of them: the presenter
    // thread's, a generated cycle's, or one of the game's): whether the
    // runtime's display times advance with the time that passes between its
    // waits (clock_displaced_). `rendered`: the wait said to render.
    void NoteRuntimeClockLocked(std::chrono::steady_clock::time_point returned, XrTime display_time, XrDuration period,
                                bool rendered);
    // "the runtime's display times ... " for the log and Dynamic's reason.
    std::string RuntimeClockTextLocked() const;
    // What paced submissions are spaced by, and the presenter thread's
    // half-refresh thresholds judged by: the period reported, at most the
    // refresh period.
    XrDuration SubmitSpacingLocked(XrDuration period) const;
    // The period the game's frames are timed by just in time and on the
    // presenter thread: the refresh period, unless the runtime holds frames
    // to a multiple of it (runtime_halving_), then the period it reports.
    XrDuration GameGridLocked() const;
    // When the paced submission for `display_time` goes to the runtime, from
    // `now` (recorded as the newest point of submit_grid_), and whether it is
    // already more than half a refresh past the time the runtime would have
    // released its wait.
    std::pair<std::chrono::steady_clock::time_point, bool>
    ScheduleSubmissionLocked(std::chrono::steady_clock::time_point now, XrTime display_time, XrDuration period);
    // Sleeps until the slot's submission is due (ScheduleSubmissionLocked).
    // Returns true when the slot was already more than half a refresh past
    // the time the runtime would have released its wait.
    bool PaceSubmission(XrTime display_time, XrDuration period);
    XrResult NextSlot(XrSession session, const FrameGenRuntimeCalls& calls, XrDuration period, XrFrameState& state);
    XrResult RunCycle(XrSession session, const XrFrameEndInfo& info, const PendingFrame& frame,
                      const FrameGenRuntimeCalls& calls,
                      std::span<const FrameGenViewGeometry> rendered_views = {});
    // Just-in-time presentation: what measuring a real frame's motion gave
    // (Generate with `analyze`).
    struct Analysis {
        std::uint64_t frame{0}; // FrameGenExecuteResult::frame
        bool synthesized{false}; // motion was measured (a previous frame to measure it against)
        std::chrono::steady_clock::time_point motion_not_before{};
        std::vector<FrameGenOutputKind> kinds;
        // Per view: how far the eye moves per unit forward in time (the
        // interval between the two real frames), in its view space, where
        // depth is used (generated frames are seen from where it will be).
        std::vector<std::array<float, 3>> velocity;
        bool depth{false}; // depth was used for a view
        // The game's vectors were merged into every view, each with its depth
        // (FrameGenExecuteResult::merged and depth): every view's cells are
        // labelled, and the engine motion map takes every view.
        bool merged{false};
    };

    // Generates one frame per fraction into the output swapchain sets from
    // the newest real frame. On success `sets` holds the generated
    // projection views, one set per fraction, and `exact` which of them
    // reproduce the newest frame exactly (its own time: an interpolated
    // fraction of 1, or a frame written unchanged); only those may carry its
    // depth, which describes its image and eye position, not a generated
    // frame's. Without `release` the output images, written or not, stay
    // acquired until ReleaseOutputs. With `analyze` it only measures the
    // newest frame's motion for just-in-time synthesis (no fractions, no
    // output images), filtered for `mode` and, interpolating, for cover
    // frames too.
    // `composition`: quad views, how each eye is composed from the views
    // (FrameGenTuning::composition).
    bool Generate(const XrCompositionLayerProjection& projection, const PendingFrame& frame, FrameGenSynthesisMode mode,
                  const std::vector<float>& fractions, std::vector<std::vector<XrCompositionLayerProjectionView>>& sets,
                  std::vector<std::uint8_t>& exact, bool release = true, Analysis* analyze = nullptr,
                  const FrameGenComposition* composition = nullptr,
                  std::span<const FrameGenViewGeometry> rendered_views = {});
    // Depth chains of a frame copy that describe images the game has since
    // replaced are dropped.
    void RecordDepthReleasesLocked(FrameCopy& copy) const;
    void DropStaleDepthLocked(FrameCopy& copy) const;
    // Likewise for color, for frames shown as they are (the layer's composed
    // frames, or a frame passed through): the runtime shows a swapchain's
    // newest image, so once a newer one was released into a copy's
    // swapchains, the copy would show that image with its own views.
    void RecordColorReleasesLocked(FrameCopy& copy) const;
    bool ColorReleasedSinceLocked(const FrameCopy& copy) const;
    // Just in time: what shows a frame as it is (`copy` of real frame `id`,
    // made for display time `time`; 0 for a frame passed through): the copy
    // while its images are still the newest; else a newer kept frame the
    // layer composed whose images are, unless a frame Frame Generation
    // writes comes between them (shown early, with its own views, correct
    // for the runtime's reprojection); else nothing (copy null).
    struct AsIs {
        const FrameCopy* copy{nullptr};
        std::uint64_t id{0};
        XrTime time{0};
    };
    // `past_written`: frames Frame Generation writes do not end the search
    // (a runtime that shows a blank refresh for a frame left open: a step
    // back later beats it).
    AsIs CurrentAsIsLocked(const FrameCopy& copy, std::uint64_t id, XrTime time, bool past_written = false) const;
    // How far each eye moves per unit of generated-frame time from the real
    // frame shown at `newest_time` (FrameGenViewRequest::shift), in that
    // eye's view space: as far as it moved since the previous real frame
    // (last_real_), whose display time `newest_time` follows. `predicted`:
    // the session extrapolates, and its eyes go where eye_prediction_ says
    // (research; interpolating keeps the eye on the line between the pair).
    std::vector<std::array<float, 3>> EyeShiftsLocked(const XrCompositionLayerProjection& projection,
                                                      XrTime newest_time, FrameGenSynthesisMode mode,
                                                      bool predicted, XrTime newest_pose_time = 0,
                                                      std::span<const FrameGenViewGeometry> rendered_views = {}) const;
    // Seconds between the real frame before (last_real_) and one at
    // `newest_time`, as their eyes were located: between their pose times
    // when both are known (over-prediction dampening moves them), else
    // between their display times.
    double EyeSecondsLocked(XrTime newest_time, XrTime newest_pose_time) const;
    // Over-prediction dampening, at a wait's return: the frame's pose time
    // from the display time it is told and the runtime's own (`native_time`;
    // 0, not known), the strength moved a step toward the setting (engaged)
    // or toward none, kept for PoseTimeFor.
    XrTime NotePoseTimeLocked(XrTime app_time, XrTime native_time, XrDuration reported_period, bool engaged,
                              std::uint64_t id);
    void ClearPoseTimesLocked();
    // The pose probe (log and trace only; PoseProbeWantedLocked). At a real
    // frame's end: its first eye as the game rendered it, kept until the
    // runtime's waits reach the refresh it is shown in (`slot_time`).
    void QueuePoseProbeLocked(const XrCompositionLayerProjection& projection, XrTime slot_time, const PendingFrame& frame);
    // Holding no lock, a runtime wait having returned `slot_time`: the kept
    // frames whose refresh that is (or was) are located at their own display
    // times, in their own spaces, under submit_mutex_ (never waited for), and
    // scored (FrameGenPredictionMeter).
    void ResolvePoseProbes(XrSession session, XrTime slot_time, XrDuration period);
    // Whether real frames are probed now: while over-prediction dampening is
    // on or the trace is written (debug logging), or by its switch
    // (VECTORXR_FRAMEGEN_POSE_PROBE=1; =0 keeps it off).
    bool PoseProbeWantedLocked() const;
    // The summary's fields: the meter's (pose*), the locates, and the
    // dampening strength and how far back it put the newest frame's pose.
    std::string PoseProbeTextLocked() const;
    // Summary statistics: the eye shift's prediction (and each candidate
    // predictor's, eyePredictMissMm), and when generation ran on the GPU.
    void NoteEyeMovementLocked(const XrCompositionLayerProjection& projection, const PendingFrame& frame,
                               std::span<const FrameGenViewGeometry> rendered_views = {});
    // Research (VECTORXR_FRAMEGEN_SYNTH_EYE_PROBE=1, log only): presenter
    // thread, holding no lock, right after a generated frame was written for
    // the refresh at `time`: asks the runtime where the views are at exactly
    // that time, in `frame`'s projection space, under submit_mutex_ (the
    // space cannot go meanwhile), and keeps the first eye, located and as
    // `views` carry it, until the real frames either side of `time` say
    // where it was (ResolveEyeProbeLocked). The views are those of the
    // runtime session's configuration (SetRuntimeViewConfiguration), the
    // first the left eye (the left context view in quad views) as in the
    // frames. `ahead`: the frame is past its real frame (extrapolated, or a
    // cover). A failed, invalid, untracked, repeated or slow answer is
    // counted and dropped.
    void ProbeEyeLocate(XrSession session, const JitFrame& frame, bool ahead,
                        const std::vector<XrCompositionLayerProjectionView>& views, XrTime time);
    // Each real frame's first eye at its display time (Generate), and the
    // probed frames it brackets with the one before scored against the line
    // between the two.
    void NoteEyeProbeRealLocked(const XrCompositionLayerProjection& projection, XrTime display_time,
                                std::uint64_t sequence);
    void ResolveEyeProbeLocked();
    // The eye probe's fields of the summary line (eyeLocate*).
    std::string EyeProbeTextLocked() const;
    void NoteGpuTimingLocked(std::uint64_t submission, const PendingFrame& frame,
                             const std::optional<FrameGenGpuWindow>& window,
                             const std::vector<FrameGenAnalysisTiming>& timings,
                             std::chrono::steady_clock::time_point capture_pending_from = {},
                               bool hardware_flow = false);
    // Called only while preparing a real frame's analysis. A multiplier
    // probe freezes this controller, including explicit setting changes.
    bool UpdateInterpolateFlowLocked(std::chrono::steady_clock::time_point now,
                                     FrameGenSynthesisMode mode, bool hardware_selected);
    void SwitchInterpolateFlowLocked(bool hardware, std::chrono::steady_clock::time_point now,
                                     const std::string& reason);
    void ResetInterpolateFlowWindowLocked(std::chrono::steady_clock::time_point now);
    std::chrono::steady_clock::time_point InterpolateFlowDelayUntilLocked(
        std::chrono::steady_clock::time_point now, FrameGenSynthesisMode mode, bool hardware_active);
    // One output image per spec in each of the first `sets` output sets.
    // `keep_replaced`: an output made anew keeps its old swapchain alive
    // (retired_outputs_) until a frame written into the new ones has been
    // submitted.
    bool EnsureOutputs(const std::vector<OutputSpec>& specs, std::size_t sets, std::string& error,
                       bool keep_replaced = false);
    // Acquires and waits the images of the first `sets` output sets.
    bool AcquireOutputs(std::size_t sets, std::string& error, bool& timed_out);
    void DestroyOutputs();
    // Destroys outputs EnsureOutputs replaced (nothing shows them any more).
    void DestroyRetiredOutputs();
    // Destroys the output sets from `keep` on (frame thread).
    void TrimOutputs(std::size_t keep);
    XrResult ReleaseOutputs(std::size_t sets);
    void RecordReal(const XrCompositionLayerProjection& projection, XrTime display_time, std::uint64_t sequence,
                    XrTime pose_time = 0, std::span<const FrameGenViewGeometry> rendered_views = {});
    void InvalidateContinuityLocked();
    // The thread that ends frames waits again: marks the begun, unclaimed
    // frames it began itself superseded; whether an engaged inline frame
    // newly was.
    bool SupersedeOwnFramesLocked();
    // A frame begins: the superseded frames begun before it were abandoned
    // (OpenXR discards them). Drops them (inline frames, or with `threaded`
    // the presenter thread's) and returns how many.
    std::size_t DropAbandonedLocked(bool threaded);
    // An inline frame ends: drops the frames this thread began before the
    // newest it began and has not ended (a later begin discarded them).
    std::size_t DropOwnDiscardedLocked();
    void BridgeAbandonedLocked(std::uint64_t sequence);
    // Counts abandoned frames, logs the first, wakes waiters.
    void NoteAbandonedLocked(std::size_t count);
    void NoteFailureLocked(const std::string& error, bool jit_output = false);
    void LogMemoryBudgetLocked();
    // `distinct`: the submission shows something the one before did not;
    // `generated`: a generated frame (not a real frame or its exact copy).
    void NoteSubmissionLocked(bool distinct, bool generated = false);
    // How long the game's xrEndFrame spent in EndFrame (summary).
    void NoteEndCall(std::chrono::steady_clock::time_point entered);

    // Threaded presentation.
    bool ThreadedEligibleLocked() const;
    // Running threaded presentation continues while this holds; unlike
    // engagement it does not need a fresh run of steady frames.
    bool StayThreadedLocked() const;
    void DropUnclaimedLocked();
    // Forgets the frames judged at the lead (it changed, or starts over).
    void ClearLeadHistoryLocked();
    void UpdateLeadLocked(bool late, std::optional<double> slack_ms, std::uint32_t lead, std::uint32_t multiplier);
    void UpdateJitLeadLocked(const JitFrame& frame, bool late, std::optional<double> slack_ms);
    void NoteWaitBacklogLocked(std::chrono::steady_clock::time_point now, std::uint64_t candidate, bool pending,
                               std::uint32_t multiplier);
    void NoteE4ReadySlackLocked(std::chrono::steady_clock::time_point now, double slack_ms, std::uint32_t lead,
                                std::uint32_t multiplier, XrDuration period);
    void ResetLeadFloorLocked(std::chrono::steady_clock::time_point now);
    void ResetE4StateLocked();
    // How long after lead_calm_since_ the next calm probe comes: probe_after,
    // or the wait below the lowest lead known to hold.
    std::chrono::milliseconds CalmProbeWaitLocked() const;
    // Just in time: a kept real frame's lead sample, once.
    void ScoreLeadLocked(JitFrame& frame, bool late);
    // A kept real frame dropped before any refresh chose it: late when its
    // views were still not captured.
    void ScoreErasedLocked(JitFrame& frame);
    // GPU-aware pacing: the capture a game wait is held for (none while
    // gating is off or not armed), and what holding it showed.
    std::optional<std::uint64_t> GpuGateMarkLocked() const;
    // A held wait ended: reached, or timed out with or without captures
    // having run since the last held wait (`progressed`). Only timeouts
    // without progress count toward turning holding off (a slow GPU is held
    // for, a stuck one not).
    void NoteGpuWaitLocked(double waited_ms, bool reached, bool progressed);
    // The newest capture mark that has run on the GPU by now, at least
    // `known` (captures run in order).
    std::uint64_t ReachedCaptureMarkLocked(std::uint64_t known) const;
    // Arms GPU-aware pacing once a window shows the game's frames reaching
    // the GPU late (real frames uncaptured when needed, or captures ending
    // after their refresh was due).
    struct GpuEvidence {
        std::uint64_t real_frames{0};
        std::uint64_t late_gpu{0};
        std::vector<double> capture_done_ms;
    };
    // `window`'s evidence, if `clean` (no pause, loading, unrendered refresh
    // or restart); with `pending`, it waits there for the next window and is
    // taken only if that one is clean too.
    void NoteGpuEvidenceLocked(std::optional<GpuEvidence>* pending, bool clean, GpuEvidence window);
    // Wakes the presenter thread and app threads waiting on slots.
    void WakeSlots();
    // Every runtime frame call goes through these, so the presenter knows the
    // runtime's frame state (waited, begun, ended) whatever its own frame
    // bookkeeping says, and never makes a call out of order.
    XrResult RuntimeWait(const FrameGenRuntimeCalls& calls, XrSession session, const XrFrameWaitInfo* info,
                         XrFrameState* state);
    XrResult RuntimeBegin(const FrameGenRuntimeCalls& calls, XrSession session, const XrFrameBeginInfo* info);
    // `paced`: the submission was scheduled (ScheduleSubmissionLocked), not
    // a frame passed straight through.
    XrResult RuntimeEnd(const FrameGenRuntimeCalls& calls, XrSession session, const XrFrameEndInfo* info, bool paced);
    bool RuntimeFrameOpenLocked() const { return runtime_ends_ < runtime_begins_; }
    bool RuntimeWaitPendingLocked() const { return runtime_waits_ > runtime_begins_; }
    // Some apps end a frame with a display time other than the one they were
    // given (MSFS adds one period and renders for that). The offset is
    // measured in periods and taken off what engaged frames are told, so the
    // content is rendered for when it is shown.
    void NoteDisplayOffsetLocked(XrTime submitted, XrTime returned, XrDuration period);
    XrDuration DisplayOffsetLocked(XrDuration period) const;
    static void StripSpace(FrameCopy& copy, XrSpace space);
    // Presenter thread only: waits until `ready` or the deadline with the
    // high-resolution timer (condition variables round to the system tick).
    bool CompositorWait(std::unique_lock<std::mutex>& lock, std::chrono::steady_clock::time_point deadline,
                        const std::function<bool()>& ready);
    // Removes a destroyed swapchain from a copy so it is never submitted.
    static void StripSwapchain(FrameCopy& copy, XrSwapchain swapchain);
    // Returns nothing when the presenter thread is not running (the caller
    // then takes the inline path).
    std::optional<XrResult> ThreadedWaitLocked(std::unique_lock<std::mutex>& lock, XrFrameState* state,
                                               const FrameGenRuntimeCalls& calls);
    XrResult ThreadedEnd(XrSession session, const XrFrameEndInfo& info, const FrameGenRuntimeCalls& calls,
                         const ThreadedFrame& frame, std::chrono::steady_clock::time_point entered,
                         const FrameGenQuadFrame* quad,
                         std::span<const FrameGenViewGeometry> rendered_views = {});
    // Just in time: the real frame is measured and kept; the presenter thread
    // shows it (an exact copy) in its own refresh and the frames generated
    // around it in theirs (between it and the one before when
    // interpolating, after it when extrapolating). Composing quad views, a
    // claimed frame is measured from its four views; any other is kept as
    // the layer composed it (JitFrame::as_is).
    XrResult ThreadedEndJit(const XrFrameEndInfo& info, const ThreadedFrame& frame,
                            std::chrono::steady_clock::time_point entered, const FrameGenQuadFrame* quad,
                            std::span<const FrameGenViewGeometry> rendered_views = {});
    // Just in time: measures a real frame (app thread) and keeps it for the
    // presenter thread. False when nothing can be generated from it. `score`
    // carries its lead sample (JitFrame::lead to capture_mark, and scored
    // when its end was already late); a frame not kept is scored on time.
    // `quad`: a claimed quad frame's composition (kept with it).
    bool AnalyzeJit(const XrCompositionLayerProjection& projection, const PendingFrame& frame, FrameGenSynthesisMode mode,
                    FrameCopy copy, const JitFrame& score, std::shared_ptr<const FrameGenQuadFrame> quad = nullptr,
                    std::span<const FrameGenViewGeometry> rendered_views = {});
    // Presenter thread, just in time: what the refresh at `time` shows: the
    // real frame `index` of jit_frames_ at `fraction` in `mode`, or nothing
    // (repeat). `due` is set when the next real frame is needed and not
    // measured yet.
    struct JitChoice {
        std::optional<std::size_t> index;
        FrameGenSynthesisMode mode{FrameGenSynthesisMode::kInterpolate};
        float fraction{1.0f};
        bool cover{false}; // past the newest real frame while the next one is late
    };
    // Of the oldest `limit` kept real frames (all by default).
    JitChoice ChooseJitLocked(XrTime time, XrDuration period, bool interpolate, bool& due,
                              std::size_t limit = SIZE_MAX) const;
    // Presenter thread, holding no lock (it makes output swapchains, which
    // takes submit_mutex_): writes the chosen frame into the next output
    // images and fills `views` with the projection views showing them.
    // False (nothing released) when it cannot.
    // What a frame is made from must have run on the GPU (written before,
    // the frame would wait for it on the runtime's queue, and everything
    // after it there): a moved frame whose motion is not measured yet
    // becomes its real frame's exact copy; a real frame not captured yet
    // gives way to `fallback` (the choice as if it had not arrived; `frame`
    // and `choice` become it), else nothing is written. A moved frame whose
    // real frame's previous images newer captures replaced in the backend's
    // history (FrameGenGpu::Writable) becomes its exact copy; one whose
    // newest images were replaced too gives way to `fallback` the same way.
    // A claimed quad frame is written composed, into one output image per
    // eye.
    struct JitWrite {
        bool exact{false};      // the real frame's exact copy
        bool uncaptured{false}; // the chosen frame was not captured yet (whether or not the fallback was written)
        bool unmeasured{false}; // a moved frame was to be written as its exact copy: its motion was not measured yet
        bool stale{false};      // a moved frame moved by the previous real frame's motion (its own not measured yet)
        // Interpolating, a frame between two real frames needed the newer
        // one's motion before it was measured: the older one moved on past
        // itself instead (the fallback, a cover frame). Late for the lead.
        bool motion_late{false};
        bool ring_exhausted{false}; // images it was to be written from were replaced by newer captures (Writable)
        // The refresh's own choice was to be moved (not a cover frame, not
        // the fallback) and newer captures had replaced its real frame's
        // previous images, its newest still kept: the ring was a capture
        // short for the lead that frame was told (NoteRingShortLocked).
        bool ring_short{false};
        std::uint64_t ring_short_id{0};         // that real frame (JitFrame::id)...
        std::uint32_t ring_short_lead{0};       // ...the lead it was told...
        std::uint32_t ring_short_multiplier{0}; // ...at this multiplier...
        bool ring_short_composed{false};        // ...a claimed quad frame's...
        std::chrono::steady_clock::time_point ring_short_at{}; // ...and when the check found it so
        bool as_is{false};      // nothing written: the frame (JitFrame::as_is) is shown as the layer composed it
        bool lock_busy{false};  // presenter thread timed out waiting for gpu_mutex_; repeated last frame cleanly
        bool failed{false};     // writing was attempted and failed: outputs, an acquire or wait, or the GPU
        bool timed_out{false};  // ...an output image the runtime did not hand back in time
        std::string error;
    };
    bool SynthesizeJit(std::optional<JitFrame>& frame, JitChoice& choice, const std::optional<JitFrame>& fallback,
                       const JitChoice& fallback_choice, XrDuration refresh_period,
                       std::vector<XrCompositionLayerProjectionView>& views, JitWrite& write);
    // Just in time: the frame `choice` shows is its real frame unchanged.
    static bool JitCopyOnly(const JitFrame& frame, const JitChoice& choice);
    void SummaryLocked(std::chrono::steady_clock::time_point now);
    // Starts the next summary window, the presenter thread's or the inline
    // one's: every window sample and count either prints starts over.
    void NewSummaryWindowLocked(std::chrono::steady_clock::time_point now, double standby);
    void StartCompositorLocked(const FrameGenRuntimeCalls& calls);
    // Lets the presenter thread present every frame in flight, then stops it.
    // When `already_stalled` is true, the caller already waited out the stall
    // timeout and skips the redundant drain wait before stopping/abandoning.
    void ExitThreadedLocked(std::unique_lock<std::mutex>& lock, bool already_stalled = false);
    // Stops the presenter thread at its next slot; frames still in flight are
    // dropped. With `limit`, waits at most that long: a thread still inside
    // a runtime call is left stopping (nothing reset) and false is returned.
    // Either way a wait past the teardown wait is logged with what the
    // thread is in.
    bool StopCompositorLocked(std::unique_lock<std::mutex>& lock,
                              std::optional<std::chrono::milliseconds> limit = std::nullopt);
    void JoinCompositorLocked(std::unique_lock<std::mutex>& lock);
    // Detaches a presenter thread that never left a runtime call (logged).
    void AbandonPresenterLocked();
    bool PresenterOwnsRuntimeLocked() const;
    XrResult ReturnAbandonedWaitLocked(XrFrameState* state);
    // Teardown takes `lock` on a mutex the presenter thread holds over its
    // runtime calls (submit_mutex_, gpu_mutex_): within the teardown wait, or
    // briefly while the thread has been inside one runtime call longer than
    // that (PresenterWedged); false (logged) when it could not.
    bool LockForTeardown(std::unique_lock<std::timed_mutex>& lock, const std::string& what);
    // The presenter thread has been inside one runtime call longer than the
    // teardown wait (read without locks).
    bool PresenterWedged() const;
    // The presenter thread's runtime call (PresenterActivity): set around
    // each one it makes, on that thread only.
    struct PresenterCall {
        PresenterCall(FrameGenPresenter& presenter, const char* call);
        ~PresenterCall();
        PresenterCall(const PresenterCall&) = delete;
        PresenterCall& operator=(const PresenterCall&) = delete;
        FrameGenPresenter* presenter{nullptr}; // null off the presenter thread
    };
    void CompositorLoop(std::uint64_t session_generation);
    static bool CopyFrame(const XrFrameEndInfo& info, FrameCopy& copy, std::string& unsupported);
    // Points `pointers` at `copy`'s layers, replacing its primary projection's
    // views with `generated` when given; those keep the copy's depth chain
    // only when `generated_depth` (an exact copy of the real frame).
    static XrFrameEndInfo BuildFrame(FrameCopy& copy, const std::vector<XrCompositionLayerProjectionView>* generated,
                                     XrSpace generated_space, XrCompositionLayerFlags generated_flags,
                                     bool generated_depth, std::vector<const XrCompositionLayerBaseHeader*>& pointers);

    mutable std::mutex mutex_;
    std::condition_variable idle_cv_;
    XrSession session_{XR_NULL_HANDLE};
    Logger* logger_{nullptr};
    FrameGenTrace trace_;
    std::mutex* queue_mutex_{nullptr};
    FrameGenSwapchainDispatch xr_{};
    std::unique_ptr<FrameGenGpu> gpu_;
    bool started_{false};
    bool user_enabled_{true};
    bool configured_enabled_{true};
    bool unsupported_composition_{false}; // this session must preserve its original submission chains
    FrameGenState state_{FrameGenState::kOff};
    std::string reason_;
    FrameGenResolvedSettings settings_;
    std::chrono::steady_clock::time_point started_at_{};
    std::uint32_t healthy_streak_{0};
    std::uint32_t engage_streak_frames_{45};
    std::chrono::milliseconds engage_min_age_{3000};
    std::chrono::milliseconds retry_delay_{10000};
    std::uint32_t retry_attempts_{3};
    std::optional<std::chrono::steady_clock::time_point> paused_at_;
    std::uint32_t automatic_retries_{0};
    // No pause for this long since the last one gives the attempts back
    // (MaybeRetryLocked): a long session's fourth pause, hours after the
    // third, still retries by itself.
    std::chrono::milliseconds retry_restore_after_{std::chrono::minutes(5)};
    // The latest pause's start, moved on to when Frame Generation ran again
    // after it (an automatic retry, a toggle): the quiet stretch's start.
    std::optional<std::chrono::steady_clock::time_point> last_pause_at_;
    std::uint32_t consecutive_failures_{0};
    std::uint32_t consecutive_demotions_{0};
    bool jit_output_failed_{false}; // a successful game-side analysis cannot settle this failure streak

    std::unordered_map<XrSwapchain, SwapchainRecord> swapchains_;
    std::vector<std::int64_t> runtime_formats_;
    std::deque<PendingFrame> frames_;
    std::uint64_t wait_sequence_{0};
    XrTime last_returned_time_{0};
    std::vector<CaptureTarget> capture_targets_;
    // Engine motion vectors (stage 2): the motion vector images a game
    // following the specification released for the last frame, captured at
    // their next release (CaptureOnRelease). Never in capture_targets_: the
    // layer holds back calls on those swapchains for a frame's submission
    // (FrameGenLazy, CapturesFrom), which flushes only the swapchains its
    // layers name, and none names these.
    std::vector<CaptureTarget> motion_targets_;
    std::vector<OutputKinds> output_kinds_;
    std::thread::id end_thread_; // the thread that last ended a frame
    bool logged_claimed_wait_{false};
    // The last superseded frame was abandoned rather than ended: frames
    // waited over superseded ones engage as usual (WaitFrame).
    bool abandons_frames_{false};
    bool logged_abandoned_frames_{false};

    // Touched by the frame thread inside EndFrame (one at a time) and by
    // Stop; mutex_ guards the parts other threads read.
    RealFrame last_real_;
    std::vector<std::vector<Output>> output_sets_; // [generated frame][view]
    bool output_release_pending_{false}; // finish refused releases before reusing or replacing these sets
    Generated extrapolated_;
    // The submission grid: when the last submission to the runtime was due
    // (a paced one's scheduled time), or was made (a frame passed straight
    // through, or a paced one sent more than half a refresh late).
    std::chrono::steady_clock::time_point submit_grid_{};
    XrDuration last_period_{0};
    // The runtime's refresh period: the period it reports, except one about
    // two to five times the refresh period already seen (a runtime cutting
    // the frame rate to that fraction may report the period it holds frames
    // to, and SteamVR with Pimax's headset driver reports a late caller's
    // own frame interval in whole refreshes), and another longer one until
    // the periods reported have agreed with it for a while
    // (refresh_candidate_: it, and since when). Dynamic judges the game's
    // rate against it, and submissions are spaced by at most it. A runtime
    // cutting the rate from its first frame is indistinguishable from a
    // headset at that fraction of the refresh rate.
    XrDuration refresh_period_{0};
    std::optional<std::pair<XrDuration, std::chrono::steady_clock::time_point>> refresh_candidate_;
    // Runtime halving (NoteRuntimeHalvingLocked): the last wait measured, its
    // source's waits over the window (when, how many refreshes the runtime
    // held each to: 1 for the next one, and whether a halved one blocked for
    // half a refresh or more), since when that source has been measured, and
    // the verdict.
    struct HalvingWait {
        std::chrono::steady_clock::time_point returned{};
        XrTime display_time{0};
        bool presenter{false};
    };
    struct HalvingSample {
        std::chrono::steady_clock::time_point returned{};
        std::uint32_t held{1};
        bool blocked{false};
    };
    std::optional<HalvingWait> halving_last_;
    std::deque<HalvingSample> halving_samples_;
    std::chrono::steady_clock::time_point halving_since_{};
    std::chrono::steady_clock::duration halving_end_total_since_wait_{};
    std::chrono::steady_clock::duration halving_end_call_since_wait_{};
    std::chrono::milliseconds halving_window_{3000};
    bool runtime_halving_{false};
    // While runtime_halving_: when the presenter thread's waits last showed
    // the runtime halving the frame rate (Dynamic stands down for one shown
    // while it is engaged).
    std::optional<std::chrono::steady_clock::time_point> halving_confirmed_at_;
    bool logged_runtime_halving_{false};
    // VECTORXR_FRAMEGEN_HALVING_PUSH=<seconds> (read at Start, 0 = off): an
    // engagement that finds the runtime holding frames to half rate keeps
    // presenting at full rate this long before Dynamic stands down for it,
    // so a runtime that dropped to half rate while Frame Generation was off
    // (Pimax Play's Smart Smoothing) can see full-rate frames and return.
    // halving_push_switch_: the switch (or SetHalvingPush) decides; otherwise
    // the profile's recoverFromHalfRate does (HalvingPushLocked).
    std::chrono::milliseconds halving_push_{0};
    bool halving_push_switch_{false};
    std::string runtime_name_; // SetRuntimeName
    bool halving_push_logged_{false}; // this engagement's push is logged
    std::uint64_t halving_pushes_{0}; // engagements that pushed through a halving report
    std::uint64_t halving_push_recoveries_{0}; // ...and saw it clear within the push
    // The runtime's own cadence: when a runtime wait blocked and returned for
    // display time phase_xr_ at phase_wall_, the wait for display time t
    // would return at phase_wall_ + (t - phase_xr_).
    std::chrono::steady_clock::time_point phase_wall_{};
    XrTime phase_xr_{0};
    bool PhaseFreshLocked(std::chrono::steady_clock::time_point now) const;
    // Since the phase was measured, a wait came back for a display time off
    // its refresh grid: the runtime echoes its caller's own interval, and
    // submissions are not held to the phase until a wait blocks again
    // (ScheduleSubmissionLocked).
    bool phase_echoed_{false};
    // The runtime's display clock (NoteRuntimeClockLocked). Varjo's runtime,
    // after nothing waited for a while (a game loading a mission), returns a
    // display time seconds to a minute ahead, then moves each wait's only
    // 10 µs on until its refreshes catch up: refreshes presented from those
    // never reach the game's frames, and the game, told them, renders for a
    // time far ahead. Displaced by a wait whose display time ran far further
    // past this process's clock than any wait's while steady
    // (clock_offset_ceiling_: SteamVR lags after a pause and catches up, which
    // never counts; taken over the first kClockWarmupWaits waits, and anew
    // after each recovery), by one that went back, or by kClockStalledWaits
    // waits in a row a refresh or more apart whose display times barely
    // moved; steady again after kClockSteadyWaits waits, over
    // kClockSteadyTime, advanced with the time between them. Displaced,
    // nothing engages, Auto holds its multiplier, and the presenter thread
    // stops: frames pass straight through, as without Frame Generation.
    struct ClockWait {
        std::chrono::steady_clock::time_point returned{};
        XrTime display_time{0};
    };
    std::optional<ClockWait> clock_last_;
    XrDuration clock_offset_ceiling_{0}; // the highest display time minus steady-clock time while steady
    std::uint32_t clock_warmup_waits_{0};  // waits the ceiling was taken over (kClockWarmupWaits)
    // The last waits judged (time since the one before, display time step,
    // offset over the ceiling), logged when the clock is displaced.
    struct ClockSample {
        XrDuration wall{0};
        XrDuration step{0};
        XrDuration over{0};
    };
    std::array<ClockSample, 8> clock_history_{};
    std::size_t clock_history_next_{0};
    bool clock_displaced_{false};
    std::chrono::steady_clock::time_point clock_displaced_at_{};
    XrDuration clock_ahead_{0};         // how far display times ran past the ceiling (0: they stalled)
    std::uint32_t clock_stalled_waits_{0}; // in a row
    std::uint32_t clock_steady_waits_{0};  // in a row, while displaced
    std::chrono::steady_clock::time_point clock_steady_since_{};
    XrDuration clock_gap_{0};                 // the time passed before the wait that displaced it
    std::uint32_t logged_clock_displacements_{0}; // logged one by one up to a few, then only in summaries
    bool clock_displacement_logged_{false};       // this one was: so is its end

    // Automatic multiplier (FrameGenAutoController): steps up while the app
    // misses its cadence, probes one step down after a steady stretch,
    // backing off when a probe fails. Its cadence's settle (OnChange) and the
    // last frame's end are Dynamic's too.
    FrameGenAutoController auto_;
    bool full_rate_{false};
    // The game's real frames: the last one's end and the smoothed interval
    // between their ends, nanoseconds (0 until measured; PauseLimitLocked).
    std::optional<std::chrono::steady_clock::time_point> real_end_;
    double real_interval_ns_{0.0};
    // Presenting from its own thread: the game's last frames' own time per
    // frame (from one wait to the next, the cadence's hold left out), ms,
    // and when the last wait's hold ended (FrameGenAutoLoad). Not just
    // in time, the game's xrEndFrame is held for its frame's slot too
    // (ThreadedEnd): the last such hold, left out of the time it falls in.
    std::array<double, 32> auto_busy_{};
    std::size_t auto_busy_count_{0};
    // Diagnostic only: calibrated capture completion after CPU generation
    // entry. Outstanding latency is not GPU service time or throughput and
    // must not be used to prohibit a lower-multiplier probe.
    std::array<double, 32> auto_capture_pending_ms_{};
    std::size_t auto_capture_pending_count_{0};
    std::chrono::steady_clock::time_point auto_busy_since_{};
    std::chrono::steady_clock::time_point auto_end_held_from_{};
    std::chrono::steady_clock::time_point auto_end_held_to_{};
    std::uint64_t auto_end_held_frame_{0}; // the frame whose end was held then
    // Auto never steps above this again in the session once video memory
    // ran near its budget: each step up allocates more output images.
    std::uint32_t auto_memory_ceiling_{4};
    std::optional<FrameGenMemoryBudget> memory_budget_;
    std::chrono::steady_clock::time_point memory_checked_at_{};
    std::uint64_t working_bytes_{0}; // the backend's own images after the last Execute (log)
    // When Generate next asks the backend for working_bytes_ (under gpu_mutex_).
    std::chrono::steady_clock::time_point working_bytes_due_{};
    std::uint64_t output_bytes_{0};  // output swapchain images, estimated from their size (log)
    std::uint64_t output_set_bytes_{0}; // one set of them
    // Since when the budget has had room for another set (UpdateAutoLocked),
    // and how often the ceiling rose again this session.
    std::optional<std::chrono::steady_clock::time_point> memory_room_since_;
    std::uint32_t memory_recoveries_{0};
    std::chrono::milliseconds memory_recovery_delay_{30000};

    // Dynamic (FrameGenDynamicPolicy): standing by, frames pass straight
    // through; engaged, the game runs at its own rate (released at most once
    // a refresh), generated frames fill the refreshes it misses, and the
    // benefit guard watches what generation adds.
    FrameGenDynamicPolicy dynamic_policy_;
    bool dynamic_standby_{true};
    std::optional<std::chrono::steady_clock::time_point> dynamic_below_since_;
    std::chrono::steady_clock::time_point dynamic_hold_until_{};
    std::chrono::milliseconds dynamic_hold_{10000};
    std::chrono::milliseconds dynamic_probe_after_{30000};
    std::chrono::steady_clock::time_point dynamic_engaged_at_{};
    bool dynamic_probing_{false};
    double passthrough_fps_{0.0}; // the game's own rate when Dynamic last engaged
    std::optional<double> dynamic_rate_check_fps_; // (e): its rate engaged, while standing by checks it
    std::string dynamic_reason_;
    std::uint64_t dynamic_engagements_{0};
    std::uint64_t dynamic_stand_downs_{0};
    std::uint64_t dynamic_probes_{0};
    std::optional<std::chrono::steady_clock::time_point> standby_since_; // standing by since (Dynamic)
    double standby_seconds_{0.0}; // earlier stand-by stretches this session

    // Session totals, never reset by summaries: summary windows and the
    // benefit guard keep a copy from their start and use the differences.
    struct Totals {
        std::uint64_t submissions{0};
        std::uint64_t distinct{0};
        std::uint64_t generated_distinct{0};
        std::uint64_t app_frames{0};
        std::uint64_t captured{0};
        std::uint64_t unready{0};      // refreshes whose real frame was not captured yet
        std::uint64_t unmeasured{0};   // moved frames written as exact copies: motion not measured yet
        std::uint64_t stale_motion{0}; // moved frames moved by the previous real frame's motion instead
        // Same successful-write population as stale_motion: moved outputs
        // and their stale-motion safety copies, including repeated writes;
        // ordinary real-frame copies are excluded. generated_distinct is a
        // submission counter and is not the denominator for this signal.
        std::uint64_t motion_outputs{0};
        std::uint64_t analyses_timed{0};
        std::uint64_t analyses_late{0};
        std::uint64_t hardware_timed{0};
        std::uint64_t hardware_late{0};
        std::uint64_t hardware_lag_ns{0};
        // Of hardware_late, the analyses whose real frame was captured in
        // time (FrameGenInterpolateFlowPolicy::capture_allowance): late
        // because of the optical flow, not the game's own frame.
        std::uint64_t hardware_late_own{0};
        std::uint64_t hardware_lag_own_ns{0};
        std::uint64_t copies_skipped{0};
        std::uint64_t ring_exhausted{0}; // refreshes whose real frame's images newer captures had replaced
        std::uint64_t stale_skipped{0};  // refreshes not submitted: nothing current to show
        // Refreshes that would have been left open, shown with a later frame
        // as it is instead (SetRuntimeBlanksOpenFrames).
        std::uint64_t stale_shown_ahead{0};
        std::uint64_t unrendered{0};     // refreshes the runtime did not render (shouldRender false)
        std::uint64_t late_cpu{0};
        std::uint64_t late_gpu{0};
        std::uint64_t gpu_waits{0};
        std::uint64_t gpu_wait_timeouts{0};
        std::uint64_t pauses{0};
        std::uint64_t unwritten_wait{0};    // an output image the runtime did not hand back in time
        std::uint64_t unwritten_failed{0};  // writing (or acquiring an output) failed
        std::uint64_t unwritten_outputs{0}; // output images could not be made
        std::uint64_t unwritten_source{0};  // no real frame to write from
        std::uint64_t non_renderable{0};    // real frames without a projection
        // Auto: frames left out of its cadence (FrameGenAutoRules).
        std::uint64_t auto_left_no_projection{0};
        std::uint64_t auto_left_pause{0};
        std::uint64_t auto_left_swapchain{0};
        std::uint64_t restarts{0};          // presenter thread starts and synthesis mode switches
        std::uint64_t lead_ups{0};
        std::uint64_t lead_downs{0};
        std::uint64_t lead_probes{0};
        std::uint64_t lead_probes_failed{0};
        std::uint64_t lead_downs_undone{0};
        // The lead's ceiling from the history ring (FrameGenStatus's of the
        // same names).
        std::uint64_t ring_short{0};
        std::uint64_t ring_short_ignored{0};
        std::uint64_t ring_short_late{0};
        std::uint64_t ring_short_would{0};
        std::uint64_t lead_ring_downs{0};
        std::uint64_t lead_ring_raises{0};
        std::uint64_t lead_ring_refused{0};
        std::uint64_t lead_ring_held{0};
        std::uint64_t lead_ring_undone{0};
        // Frames of the layer's quad compose site, by route (FrameGenQuadRoute).
        std::uint64_t quad_claimed{0};
        std::uint64_t quad_uncaptured{0};
        std::uint64_t quad_busy{0};
        std::uint64_t quad_declined{0};
        std::uint64_t quad_not_presenting{0};
        std::uint64_t quad_setups{0};     // views set up from a frame not captured
        std::uint64_t quad_unanalyzed{0}; // claimed frames whose analysis failed
        // Presenter-thread runtime waits measured for halving, and of those
        // halved (NoteRuntimeHalvingLocked).
        std::uint64_t halving_measured{0};
        std::uint64_t halving_halved{0};
        // Times the runtime's display clock was displaced, and runtime waits
        // that found it so (NoteRuntimeClockLocked).
        std::uint64_t clock_displacements{0};
        std::uint64_t clock_unsteady_waits{0};
        // Runtime waits made (RuntimeWait), and of those, ones that blocked
        // (at least max(1 ms, a tenth of a refresh), as NotePhaseLocked counts).
        std::uint64_t runtime_waits_timed{0};
        std::uint64_t runtime_waits_blocked{0};
    };
    // ", quad=..." for summaries over the window since `start` (empty when
    // no frame of the quad compose site ended in it).
    std::string QuadSummaryLocked(const Totals& start) const;
    // ", runtimeClock=..." for summaries (empty while the runtime's display
    // clock stayed steady over the window).
    std::string ClockSummaryLocked(const Totals& start) const;
    // The 30 s summaries' share on Auto: frames left out of its cadence in
    // the window, by reason.
    std::string AutoSummaryLocked(const Totals& start) const;
    Totals totals_;
    Totals summary_totals_;            // at last_summary_
    double summary_standby_seconds_{0.0};
    std::chrono::milliseconds summary_interval_{30000};
    // The benefit guard's window (Dynamic engaged).
    struct GuardWindow {
        bool valid{false};
        std::chrono::steady_clock::time_point start{};
        Totals totals;
    };
    GuardWindow guard_;
    std::array<std::uint32_t, 5> guard_failing_{}; // windows in a row each trigger (a)-(e) failed
    std::vector<double> guard_capture_done_ms_;

    // GPU-aware pacing (VECTORXR_FRAMEGEN_GPU_AHEAD: off, 0, 1, 2 or
    // always): a game wait is held until the capture recorded at the begin
    // of the frame gpu_frames_ahead_ - 1 before the newest begun one has run
    // on the GPU (0: the newest capture). Armed by evidence, then for the
    // session; turned off after kGpuTimeoutsBeforeOff timeouts in a row with
    // no capture running meanwhile (a slow GPU is held for, a stuck one not).
    bool gpu_gate_enabled_{true};
    bool gpu_gate_armed_{false};
    // Immediate GPU capture-backlog detector (arms within ~0.5-1 s when >1
    // frame stays pending on a progressing GPU, across all multipliers/APIs).
    struct GpuBacklogState {
        std::uint64_t disruptions{0};
        std::uint64_t last_pending_reached{0};
        std::uint32_t waits{0};
        std::uint32_t pending{0};
        std::uint32_t pending_progress{0};
        std::chrono::steady_clock::time_point since{};
        std::chrono::steady_clock::time_point last_wait{};
        std::chrono::steady_clock::time_point quiet_until{};
    };
    GpuBacklogState gpu_backlog_;
    // Sustained first-use age safety guard & queue timing trace switches.
    FrameGenSourceBudget source_budget_;
    bool source_budget_override_{false};
    bool trace_queue_{false};
    bool continuous_dynamic_{false};
    // Unified E4 GPU+analysis readiness slack tracker and gentle sub-slot phase
    // alignment (aligns readiness just before synthesis enqueue without losing FPS).
    struct E4SlackSample {
        std::chrono::steady_clock::time_point at{};
        double slack_ms{0.0};
        std::uint32_t lead{0};
        std::uint32_t multiplier{0};
    };
    std::deque<E4SlackSample> e4_slack_;
    double phase_delay_ms_{0.0};
    std::uint32_t cadence_held_streak_{0};
    std::uint32_t e4_failed_lead_{0};
    std::chrono::steady_clock::time_point e4_failed_until_{};
    std::chrono::milliseconds e4_failed_backoff_{1500};
    // Rolling hardware optical-flow latency samples for immediate latency-aware
    // flow selection (avoids waiting for multi-window failure cascades on 8-11 ms OFA).
    std::deque<double> hw_measure_lag_ms_;
    std::deque<double> hw_ofa_ms_;
    std::uint64_t interpolate_flow_budget_pixels_{0};
    // The last summary window's evidence for GPU-aware pacing, pending the
    // next window (NoteGpuEvidenceLocked).
    std::optional<GpuEvidence> summary_evidence_;
    void ArmGpuGateLocked(const std::string& why);
    int gpu_frames_ahead_{1};
    std::uint32_t gpu_timeouts_in_row_{0};
    std::uint64_t gpu_reached_mark_{0}; // the newest capture mark seen run (ReachedCaptureMarkLocked)
    std::uint32_t gpu_waiters_{0}; // app threads inside WaitCapture (Stop waits for them)
    std::uint64_t last_capture_mark_{0};
    std::deque<std::uint64_t> begun_capture_marks_; // ThreadedFrame::capture_mark, newest last

    std::uint64_t generated_{0};
    std::uint64_t repeated_{0};
    std::uint64_t failures_{0};
    std::uint64_t demoted_{0};
    std::uint64_t abandoned_frames_{0};
    std::uint64_t captured_{0};
    mutable std::deque<std::chrono::steady_clock::time_point> app_frames_;
    mutable std::deque<std::chrono::steady_clock::time_point> submissions_;
    mutable std::deque<std::chrono::steady_clock::time_point> distinct_submissions_;
    std::uint64_t repeated_submissions_{0}; // since the last summary
    // The generated set the presenter thread last showed: (Generated::generation, index).
    std::optional<std::pair<std::uint64_t, std::size_t>> last_shown_set_;
    std::uint64_t next_generation_{1};
    std::chrono::steady_clock::time_point last_summary_{};
    // Per summary window: time the app spends between its wait returning and
    // its end, and engaged cycles whose first slot was already late.
    double app_work_ms_{0.0};
    std::uint64_t app_work_frames_{0};
    std::uint64_t cycles_{0};
    std::uint64_t late_cycles_{0};
    bool last_cycle_started_late_{false};
    bool logged_first_generation_{false};
    bool logged_depth_{false};
    std::uint32_t logged_depth_decisions_{0};
    std::string logged_hardware_status_; // last optical flow hardware status logged
    bool logged_depth_info_{false};
    // The game's depth description, logged in full whenever it changes
    // (RecordCaptureTargetsLocked; every change for the first 20
    // lines, then at most a line per 5 s with the changes between).
    struct DepthViewDescription {
        XrSwapchain color{XR_NULL_HANDLE};
        std::uint32_t color_slice{0};
        std::array<std::int32_t, 4> color_rect{}; // x, y, width, height
        XrSwapchain depth{XR_NULL_HANDLE};
        std::uint32_t depth_slice{0};
        std::array<std::int32_t, 4> depth_rect{};
        std::array<float, 4> encoding{}; // minDepth, maxDepth, nearZ, farZ
        bool operator==(const DepthViewDescription&) const = default;
    };
    std::vector<DepthViewDescription> depth_description_;        // empty: no view has depth
    std::vector<DepthViewDescription> logged_depth_description_; // the last one logged
    std::uint64_t depth_description_changes_{0}; // since the last line
    std::uint64_t depth_description_frames_{0};  // since the last line
    std::uint32_t depth_description_lines_{0};
    std::chrono::steady_clock::time_point depth_description_logged_at_{};
    void LogDepthDescriptionLocked(const XrCompositionLayerProjection& projection);
    // The game's view sizes (each projection view's region), logged as the
    // depth description is: every change replaces the backend's images for
    // the view (a reallocation and a wait for the GPU), so a game varying
    // them shows here.
    std::vector<FrameGenExtent> view_extents_;
    std::vector<FrameGenExtent> logged_view_extents_;
    std::uint64_t view_extent_changes_{0}; // since the last line
    std::uint64_t view_extent_frames_{0};  // since the last line
    std::uint32_t view_extent_lines_{0};
    std::chrono::steady_clock::time_point view_extents_logged_at_{};
    void LogViewExtentsLocked(const XrCompositionLayerProjection& projection);
    // The depth check's batches, one Debug line each (at most one a second).
    std::uint32_t logged_depth_batches_{0};
    int logged_empty_view_{-1}; // FrameGenDepthStatus::empty_view last logged
    std::chrono::steady_clock::time_point depth_batch_logged_at_{};
    bool logged_capture_failure_{false};
    bool logged_uncaptured_{false};
    void* timer_{nullptr}; // high-resolution waitable timer, frame thread only

    // Threaded presentation. The presenter thread owns the runtime frame loop
    // while compositor_running_; app threads hand it real frames through
    // slot_request_/slot_offer_. Lock order: submit_mutex_, queue,
    // gpu_mutex_, mutex_. GPU work never holds mutex_, which the presenter
    // thread needs every refresh.
    std::thread compositor_;
    void* compositor_timer_{nullptr};
    void* compositor_wake_{nullptr}; // auto-reset event behind slot_cv_ for the presenter thread
    FrameGenRuntimeCalls compositor_calls_;
    bool compositor_running_{false};
    bool compositor_stop_{false};  // close the current slot and exit
    bool compositor_drain_{false}; // exit once no application frame is in flight
    std::uint64_t drain_started_slot_{0}; // slot_index_ when the drain began (kDrainRefreshes)
    bool threaded_disabled_{false};
    bool logged_threaded_{false};
    std::condition_variable slot_cv_;
    std::uint64_t slot_index_{0}; // runtime slots the presenter thread has waited
    XrTime slot_time_{0};
    XrDuration slot_period_{0};
    bool slot_should_render_{true};
    std::deque<ThreadedFrame> threaded_frames_;
    std::uint64_t threaded_id_{1ull << 48}; // apart from inline sequences, so continuity never spans modes
    std::optional<std::uint64_t> last_release_slot_;
    double app_latency_ms_{0.0}; // smoothed time from a wait returning to its end (log)
    // Refreshes between a wait's release and the slot its frame is predicted
    // for: one more after two late frames among the last ten, one fewer
    // after seven of ten arriving more than a refresh before their deadline,
    // so a single hitch does not add latency for good. Only frames
    // predicted with the current lead move it, so frames in flight do not
    // move it twice. An early frame is held until its slot, which delays the
    // app's next frame; a lead that is too long therefore slows the app, not
    // just adds latency. That is why a GPU-bound game's frames rarely show
    // the slack that would take a slot off (DCS, 2026-10-09: captured ~9 ms
    // before their refresh at a lead of 5 and of 8 alike, the lead climbing
    // after each burst of hitches): after a calm while a slot is taken off
    // anyway (a probe, FrameGenLeadPolicy).
    std::uint32_t lead_slots_{0};
    std::deque<std::uint8_t> lead_history_; // last frames at the current lead: 0 on time, 1 late, 2 slack
    std::deque<bool> lead_share_history_;   // FrameGenLeadPolicy::late_share: the last 100 frames at it, late or not
    bool lead_switch_{false};               // VECTORXR_FRAMEGEN_LEAD is set (read at Start): it decides the share
    // FrameGenLeadPolicy::hitch_events, at the current lead: when the last
    // late event began, and the events within event_window.
    std::optional<std::chrono::steady_clock::time_point> lead_event_start_;
    std::deque<std::chrono::steady_clock::time_point> lead_events_;
    FrameGenLeadPolicy lead_policy_;
    std::chrono::steady_clock::time_point lead_calm_since_{}; // the lead's last step (none yet: unset)
    struct LeadProbe {
        std::chrono::steady_clock::time_point at;
        std::uint32_t from{0}; // the lead before it
        // Its first frames are not judged: the game's pacing still follows
        // the lead before it.
        std::uint32_t grace{2};
        bool slack{false}; // a step down for frames with a refresh to spare, not a calm probe
        // A lowering of the history ring's ceiling, taken for the calm probe
        // already due (NoteRingShortLocked): judged by the ring's hitch
        // events (LeadRing::late_event), and its failure counts as
        // lead_ring_undone, not as a failed probe.
        bool ring{false};
    };
    std::optional<LeadProbe> lead_probe_; // a probe being judged
    std::uint32_t lead_floor_{0};         // the lowest lead known to hold (0: none yet)
    // lead_floor_ as a probe last set it (held, or undone above it): frames
    // late at the floor lift it one refresh above this at most.
    std::uint32_t lead_floor_proven_{0};
    // The wait before a try below lead_floor_proven_: explore_after, doubled
    // by each failure there.
    std::chrono::milliseconds lead_explore_after_{10000};
    // The wait before a probe back to lead_floor_proven_ from a floor late
    // frames raised: explore_after, doubled by each that failed (a hitch can
    // come during one), explore_after again once one holds or a probe proves
    // another lead (UpdateLeadLocked).
    std::chrono::milliseconds lead_return_after_{10000};
    // Frames were late at lead_floor_ or below it (a probe or step down
    // undone): steps down for slack below it also wait, as calm probes do.
    bool lead_floor_failed_{false};
    // The lead's ceiling from the history ring (FrameGenLeadPolicy::ring_ceiling)
    // at one multiplier, for this presenter run (or until the multiplier or
    // Dynamic is switched): each multiplier keeps its own, and its own waits.
    struct LeadRing {
        std::uint32_t ceiling{0}; // 0: none, the cap is 4 refreshes per real frame
        // When it last moved, and the wait before frames late at it raise it
        // again: explore_after, doubled each time a raise is undone within
        // explore_after (up to explore_max).
        std::chrono::steady_clock::time_point changed_at{};
        std::chrono::milliseconds retry{10000};
        bool raised{false}; // the last move raised it
        // A lowering judged as a probe is, for FrameGenLeadPolicy::judge from
        // its time (longer while a late event that began within it awaits a
        // second, RingJudgedLocked): two late events at it put `previous`
        // (the ceiling before) back at once, and `from` (the lead it
        // lowered) is needed.
        std::optional<std::chrono::steady_clock::time_point> trial;
        std::uint32_t trial_from{0};
        std::uint32_t trial_previous{0};
        // The lead policy's own state before a lowering not taken for its
        // calm probe: undone, it is put back, as though never tried
        // (UpdateLeadLocked), so the policy's own probes keep their times.
        std::chrono::steady_clock::time_point trial_calm{};
        std::uint32_t trial_floor{0};
        std::uint32_t trial_proven{0};
        bool trial_floor_failed{false};
        // The first late frame of the last late event at the ceiling (frames
        // late within hitch_span of it are that event), while lowered: a
        // second within event_window of it undoes a lowering being judged,
        // or raises the ceiling once its retry wait has run out. A lone
        // hitch does neither.
        std::optional<std::chrono::steady_clock::time_point> late_event;
        // The lowest lead frames late a refresh below it showed the game
        // needs (a lowering from it undone, the ceiling's own verdict; a
        // probe or step down of the policy's says nothing of the ring): no
        // lowering goes below it until explore_max after `needed_at`.
        std::uint32_t needed{0};
        std::chrono::steady_clock::time_point needed_at{};
        // Refreshes per real frame when it was lowered. A game that slows a
        // refresh in (ring - 2) since (ring - 1 interpolating) has the ring
        // hold a lead more: under Dynamic, and under Auto holding its
        // multiplier through longer frames, the ceiling goes. Auto's once
        // the game has been that much slower since `slower_since` for
        // kLeadCapSettle: a hitch is no slower game.
        double interval{0.0};
        std::optional<std::chrono::steady_clock::time_point> slower_since;
        // Turned off: the ceiling it would have set (ringWould counts
        // lowerings, not every ring-short pair at a lead it would have left).
        std::uint32_t would{0};
    };
    // Index 2-4 (the multiplier).
    std::array<LeadRing, 5> lead_ring_{};
    // The first real frame that found the ring a capture short at a lead and
    // multiplier, while a second one is awaited within event_window.
    struct LeadRingEvent {
        std::chrono::steady_clock::time_point at;
        std::uint64_t frame{0};
        std::uint32_t lead{0};
        std::uint32_t multiplier{0};
    };
    std::optional<LeadRingEvent> lead_ring_event_;
    // How long after the presenter thread's wait returned each ring-short
    // refresh was found so (ringShortWriteMs), this summary window.
    std::vector<double> ring_short_write_ms_;
    // VECTORXR_FRAMEGEN_LEAD_CEILING (none: the policy's): outranks
    // FrameGenLeadPolicy::ring_ceiling, so a policy set later keeps it.
    std::optional<bool> ring_ceiling_env_;
    std::uint32_t logged_ring_moves_{0}; // ceiling moves logged this session (at most 16)
    bool logged_ring_held_{false};       // a refused lowering logged this run
    bool RingCeilingLocked() const { return ring_ceiling_env_ ? *ring_ceiling_env_ : lead_policy_.ring_ceiling; }
    // The lead the ring holds at any capture timing at `multiplier`
    // (FrameGenRingLeadFloor, at a refresh per real frame for Dynamic).
    std::uint32_t RingLeadFloorLocked(std::uint32_t multiplier) const;
    // Auto holds its multiplier through real frames that take longer
    // (FrameGenAutoRules::fill_hold), each refresh generated for its time.
    bool AutoHoldsLongerFramesLocked() const {
        return jit_ && settings_.multiplier == FrameGenMultiplier::kAuto && auto_.Rules().fill_hold;
    }
    // Auto's cap at 2x while the game takes longer than two refreshes a
    // frame: 4 refreshes per real frame as measured. It moves once the
    // measure has asked for more, or for less, for kLeadCapSettle, by the
    // least asked for in that time: followed frame by frame, the cap came
    // down 60 times a minute in a game at 40 to 45 fps (Star Citizen,
    // 2026-12-21), and with each the lead above it and its history.
    static constexpr std::chrono::milliseconds kLeadCapSettle{1000};
    struct AutoLeadCap {
        std::uint32_t cap{0}; // 0: 4 * multiplier
        std::uint32_t next{0};
        std::optional<std::chrono::steady_clock::time_point> since;
    } auto_lead_cap_;
    void UpdateAutoLeadCapLocked(std::uint32_t multiplier, std::chrono::steady_clock::time_point now);
    // The lead's cap at `multiplier` before the ring's ceiling: 4 refreshes
    // per real frame.
    std::uint32_t BaseLeadCapLocked(std::uint32_t multiplier) const;
    // The lead's cap at `multiplier`: that, or the ring's ceiling below it
    // (never below the ring's floor).
    std::uint32_t LeadCapLocked(std::uint32_t multiplier) const;
    // A lowering of `ring` still judged at `now`: within judge of it, or
    // while a late event that began within judge awaits a second.
    bool RingJudgedLocked(const LeadRing& ring, std::chrono::steady_clock::time_point now) const;
    // Drops every multiplier's ceiling, its waits and what was proved: a new
    // run, or a switch of the multiplier or of Dynamic.
    void ResetRingCeilingLocked();
    // Dynamic, and Auto holding its multiplier through longer frames: drops
    // the ceiling at `multiplier` once the game has slowed enough since its
    // lowering for the ring to hold a lead more.
    void ExpireRingCeilingLocked(std::uint32_t multiplier, std::chrono::steady_clock::time_point now);
    // Brings the lead (and its floors) down to `cap`, its history and any
    // probe dropped: a lead above its cap is told the cap, and no frame would
    // match it to be scored.
    void ClampLeadLocked(std::uint32_t cap);
    // A refresh found the ring a capture short (JitWrite::ring_short): taken
    // for the lead when the presenter thread was not late itself, lowering
    // the ceiling once two real frames did (presenter thread, under mutex_).
    void NoteRingShortLocked(const JitWrite& write, std::chrono::steady_clock::time_point returned, XrDuration period);
    // A new run measures its lead afresh (StartCompositorLocked, Start).
    void ResetLeadLocked();
    // Dynamic: refreshes between real frames' slots, smoothed, and the slot
    // the last real frame was shown in.
    double dynamic_interval_slots_{0.0};
    std::optional<std::uint64_t> last_offer_slot_;
    std::uint32_t dropped_unbegun_{0}; // dropped frames whose begin is still to come
    std::uint32_t dropped_unended_{0}; // dropped frames whose end is still to come
    // Of those, begun frames the ending thread had superseded: its next begin
    // abandons them, its next end ends one.
    std::uint32_t dropped_superseded_{0};
    // Runtime frame calls that succeeded this session.
    std::uint64_t runtime_waits_{0};
    std::uint64_t runtime_begins_{0};
    std::uint64_t runtime_ends_{0};
    bool logged_order_guard_{false};
    double display_offset_periods_{0.0};
    std::uint32_t display_offset_samples_{0};
    std::uint64_t display_offset_earlier_{0}; // frames ended for an earlier time than given (not compensated)
    // For the watchdog logs and PresenterActivity (read without locks).
    std::atomic<const char*> compositor_phase_{"stopped"};
    bool logged_watchdog_{false};
    // The presenter thread (its Windows thread id), the runtime call it is in
    // (PresenterCall) and since when (steady clock, ns): read without locks.
    std::atomic<std::uint32_t> compositor_thread_id_{0};
    std::atomic<const char*> presenter_call_{nullptr};
    std::atomic<std::int64_t> presenter_call_since_{0};
    std::atomic<std::int64_t> teardown_wait_ms_{2000};
    std::atomic<bool> abandoned_{false};
    std::atomic<bool> compositor_thread_active_{false};
    std::atomic<bool> session_ending_{false};
    std::atomic<std::uint64_t> session_generation_{0};
    bool logged_abandoned_start_{false};
    bool logged_swallowed_{false};
    std::optional<SlotRequest> slot_request_;
    std::optional<SlotOffer> slot_offer_;
    bool offer_done_{false};
    FrameCopy newest_copy_;              // the newest real frame's layers
    FrameCopy passthrough_copy_;         // the last frame passed straight through
    bool generation_pending_{false};     // frames are being generated from newest_copy_
    bool generated_ready_{false};        // extrapolated_ belongs to newest_copy_
    std::size_t next_generated_set_{0};
    std::uint64_t skipped_generated_{0}; // generated frames passed over: made for a refresh already past
    // Just-in-time presentation (latched when the presenter thread starts).
    bool jit_{false};
    std::deque<JitFrame> jit_frames_; // oldest first
    // The last frame the presenter thread submitted (real frame id, mode,
    // fraction), for distinct-frame counting, and what was submitted: the
    // layers, with the views showing Frame Generation's output images when
    // it wrote the frame, or, shown as it is, without (a refresh nothing is
    // written for repeats exactly that, never an older frame).
    std::optional<std::tuple<std::uint64_t, int, float>> jit_shown_;
    std::vector<XrCompositionLayerProjectionView> jit_views_;
    FrameCopy jit_content_;
    bool jit_shown_as_is_{false}; // jit_content_ was shown as it is (jit_views_ empty)...
    std::uint64_t jit_content_id_{0}; // ...of this real frame (0: one passed through)
    XrTime jit_content_time_{0};  // ...made for this display time
    bool jit_exact_{false}; // they were a real frame's exact copy
    // The presenter thread began a runtime frame and did not end it (nothing
    // current to show): the runtime shows its last frame again, and the next
    // begin discards it.
    bool presenter_frame_open_{false};
    bool jit_interpolate_{false}; // the presenter thread interpolates (latched with jit_)
    // Just in time, the real frames a canvas's ring keeps
    // (FrameGenTuning::history_ring): chosen as the presenter thread starts,
    // five where video memory allows, else three (CanvasRingLocked).
    std::uint8_t jit_canvas_ring_{3};
    // Extrapolating just in time, a frame whose motion is not measured yet
    // is moved by the previous real frame's (VECTORXR_FRAMEGEN_STALE_MOTION=0:
    // shown unchanged instead).
    bool stale_motion_enabled_{true};
    // The ring each canvas choice last logged (0: none yet this session).
    std::uint8_t logged_canvas_ring_{0};
    // What the backend's views hold since the last Execute (a ring, and the
    // estimated video memory of one slot of those views): process video
    // memory includes it until Stop frees it, so CanvasRingLocked counts
    // those slots once.
    std::uint8_t held_ring_{0};
    std::uint64_t held_slot_bytes_{0};
    std::uint8_t CanvasRingLocked();
    // Stage 7: whether the views' ring slots hold the engine motion map's
    // labels and world motion (counted per slot): the map on, the vectors
    // merged in (from Assist) on a backend that reads them, in a session
    // whose frames came with vectors the layer reads (not bridged).
    bool EngineMapRingLocked() const;
    // The real frames the backend keeps for a frame of this path.
    std::uint8_t JitRingLocked(bool quad) const {
        return quad ? FrameGenHistoryRing(true) : jit_canvas_ring_;
    }
    bool logged_jit_{false};
    bool jit_started_{false}; // a frame was written just in time since the presenter thread started
    std::uint64_t newest_copy_id_{0}; // the ThreadedFrame::id newest_copy_ came from
    bool newest_copy_fresh_{false};   // newest_copy_ came from a frame ended since the presenter thread started

    // Quad views (FrameGenQuadFrame), under mutex_. Offered: the layer's quad
    // compose site offers frames Frame Generation could compose (latched
    // into quad_mode_ when the presenter thread starts); a switch between
    // composing them and the layer's composed views restarts that thread.
    bool quad_offered_{false};
    bool quad_mode_{false};
    bool quad_switch_pending_{false};
    std::optional<std::uint64_t> quad_claim_id_; // the ThreadedFrame claimed and not yet ended
    std::array<FrameGenExtent, 4> quad_extents_{};
    std::array<QuadCapture, 4> quad_captures_{};
    // Writing composed frames kept failing: the layer composes them until
    // then (doubling from quad_decline_first_ up to quad_decline_longest_).
    std::chrono::steady_clock::time_point quad_declined_until_{};
    // Legacy test override: only Dynamic is forced to shader. Production
    // uses settings_.interpolate_flow (the old env switch maps to hardware).
    bool interpolate_on_shaders_{false};
    FrameGenInterpolateFlowPolicy interpolate_flow_policy_;
    // VECTORXR_FRAMEGEN_FLOW_FALLBACK=legacy (read at Start): Auto leaves
    // hardware flow on every refresh whose real frame was not captured yet
    // and on any late hardware analysis, as before 0.22. Off, only the
    // flow's own lateness counts (UpdateInterpolateFlowLocked).
    bool interpolate_flow_legacy_{false};
    std::optional<FrameGenInterpolateFlow> interpolate_flow_env_;
    std::optional<FrameGenInterpolateFlow> interpolate_flow_selected_;
    bool interpolate_flow_hardware_selected_{false};
    bool interpolate_flow_hardware_{true};
    std::optional<bool> interpolate_flow_available_;
    std::string interpolate_flow_active_;
    std::string interpolate_flow_reason_;
    struct InterpolateFlowWindow {
        std::chrono::steady_clock::time_point start{};
        Totals totals;
    };
    std::optional<InterpolateFlowWindow> interpolate_flow_window_;
    std::uint32_t interpolate_flow_bad_windows_{0};
    bool interpolate_flow_probing_{false};
    std::chrono::steady_clock::time_point interpolate_flow_probe_started_{};
    std::chrono::steady_clock::time_point interpolate_flow_probe_due_{};
    std::chrono::milliseconds interpolate_flow_backoff_{60000};
    std::uint64_t interpolate_flow_switches_{0};
    std::uint64_t interpolate_flow_probes_{0};
    std::uint64_t interpolate_flow_fallbacks_{0};
    std::chrono::milliseconds interpolate_flow_delay_{0};
    std::chrono::milliseconds interpolate_flow_delay_for_{25000};
    // Anchored after backend/driver setup, on the first actual hardware
    // Interpolate analysis. Once expired it stays expired for this session,
    // including across frame resets and recovery probes.
    std::optional<std::chrono::steady_clock::time_point> interpolate_flow_delay_started_;
    bool logged_interpolate_on_shaders_{false};
    bool logged_interpolate_on_hardware_{false};
    std::chrono::milliseconds quad_decline_first_{10000};
    std::chrono::milliseconds quad_decline_longest_{80000};
    std::chrono::milliseconds quad_decline_{10000};
    std::uint64_t quad_write_declines_{0};
    bool quad_decline_resumes_{false}; // a decline started: log when composing resumes
    std::uint32_t quad_unwritten_in_row_{0}; // presenter thread: attempted writes that failed in a row
    std::uint32_t logged_quad_write_failures_{0};
    bool logged_quad_lost_claim_{false};
    bool logged_quad_unanalyzed_{false};
    // Presenter thread (and Stop): output images replaced while composing
    // quad views, kept alive while the last frame written still shows them
    // (until a frame written into the new ones has been submitted, or the
    // thread exits).
    std::vector<Output> retired_outputs_;
    std::uint64_t jit_covers_{0};   // refreshes shown past the newest real frame while the next was late (summary)
    XrTime last_target_time_{0};    // just in time: the display time the newest waited frame was told
    // Real frames generated from, and how many of them used the game's depth,
    // since the last summary.
    std::uint64_t depth_window_frames_{0};
    std::uint64_t depth_window_used_{0};
    // What the last generated frames knew about the game's depth (Status).
    bool depth_seen_{false};     // views were generated at all
    bool depth_sent_{false};     // they carried depth
    bool depth_readable_{false}; // and the backend could read it
    FrameGenDepthStatus depth_status_;
    // How far generated frames moved with the eye (the last one per real
    // frame, millimeters) since the last summary.
    double shift_window_sum_mm_{0.0};
    double shift_window_max_mm_{0.0};
    std::uint64_t shift_window_frames_{0};
    // How far the first eye moved between real frames, and how far that was
    // from continuing its movement between the two before (the eye shift's
    // prediction), millimeters, since the last summary.
    std::optional<std::array<double, 3>> eye_velocity_; // meters per second
    std::uint64_t eye_velocity_sequence_{0};
    double eye_move_sum_mm_{0.0};
    double eye_miss_sum_mm_{0.0};
    std::uint64_t eye_frames_{0};
    // The first eye at the three newest consecutive real frames (the newest
    // is eye_history_sequence_'s), and how far each candidate predictor
    // (kFrameGenEyeCandidates) put it from the next one, millimeters, since
    // the last summary (research, VECTORXR_FRAMEGEN_SYNTH_EYE).
    std::vector<FrameGenEyeSample> eye_history_;
    std::uint64_t eye_history_sequence_{0};
    std::array<double, 5> eye_predict_sum_mm_{};
    std::uint64_t eye_predict_frames_{0};
    // Research (VECTORXR_FRAMEGEN_SYNTH_EYE_PROBE=1, read at Start): the
    // runtime asked where the views are at each generated frame's own display
    // time (ProbeEyeLocate). Nothing it learns changes a frame. Stopped for
    // the session after kEyeProbeSlowStop slow calls.
    bool eye_probe_{false};
    bool depth_bridge_probe_{false}; // DepthBridgeProbe
    bool eye_probe_stopped_{false};
    std::uint32_t eye_probe_slow_calls_{0}; // this session's
    // The runtime session's view configuration (SetRuntimeViewConfiguration):
    // the one the probe's locates ask for.
    XrViewConfigurationType runtime_view_configuration_{XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO};
    bool runtime_blanks_open_frames_{false}; // SetRuntimeBlanksOpenFrames
    bool logged_open_frame_shown_{false};
    // Probed frames waiting for the real frame after their time: the first
    // eye where the runtime put it and where the frame was shown from, in
    // the space of the real frame it was written from. `ahead`: past that
    // real frame (extrapolated, or a cover), else between two real frames.
    struct EyeProbeFrame {
        XrTime time{0};
        XrSpace space{XR_NULL_HANDLE};
        bool ahead{false};
        std::array<double, 3> located{};
        std::array<double, 3> used{};
    };
    std::deque<EyeProbeFrame> eye_probe_pending_;
    // The newest real frames' first eye at their own display times; each
    // continuous with the one before it (consecutive, same space) or not.
    struct EyeProbeReal {
        XrTime time{0};
        XrSpace space{XR_NULL_HANDLE};
        std::uint64_t sequence{0};
        bool continuous{false};
        std::array<double, 3> position{};
    };
    std::deque<EyeProbeReal> eye_probe_reals_;
    // The previous answer's first eye and its display time: a later time
    // answered with exactly the same position is a runtime not predicting.
    std::optional<std::array<float, 3>> eye_probe_last_;
    XrTime eye_probe_last_time_{0};
    // Since the last summary. Index 0: frames ahead of their real frame,
    // 1: frames between two real frames.
    struct EyeProbeWindow {
        std::uint64_t calls{0};
        double call_ms_sum{0.0};
        double call_ms_max{0.0};
        std::uint64_t failed{0};    // the call failed, or located no view
        std::uint64_t invalid{0};   // no valid position
        std::uint64_t untracked{0}; // a valid position, not tracked
        std::uint64_t same{0};      // the previous answer's position for a later time
        std::uint64_t slow{0};      // the call took longer than kEyeProbeSlowMs
        std::uint64_t gone{0};      // the frame's space went before it could be asked
        std::uint64_t unresolved{0}; // no continuous real frames either side of its time
        std::array<std::uint64_t, 2> apart{};        // located against used
        std::array<double, 2> apart_sum_mm{};
        std::array<std::uint64_t, 2> resolved{};     // scored against the real frames' line
        std::array<double, 2> located_miss_sum_mm{};
        std::array<double, 2> used_miss_sum_mm{};
    };
    EyeProbeWindow eye_probe_window_;
    // The pose probe (QueuePoseProbeLocked, ResolvePoseProbes): how far each
    // real frame's rendered pose is from the runtime's answer for the
    // refresh it is shown in, asked once that refresh is waited for. Stopped
    // for the session after kEyeProbeSlowStop slow calls, as the eye probe.
    bool pose_probe_{true};         // not switched off
    bool pose_probe_forced_{false}; // switched on, whatever the settings say
    bool pose_probe_stopped_{false};
    std::uint32_t pose_probe_slow_calls_{0};
    struct PoseProbeFrame {
        std::uint64_t sequence{0};
        XrTime slot_time{0};
        XrTime app_time{0};
        XrTime pose_time{0};
        XrSpace space{XR_NULL_HANDLE};
        XrPosef rendered{};
    };
    std::deque<PoseProbeFrame> pose_probe_pending_;
    std::atomic<bool> pose_probe_waiting_{false}; // some frame is kept (read without the lock)
    std::uint64_t pose_probe_last_sequence_{0};
    XrSpace pose_probe_last_space_{XR_NULL_HANDLE};
    XrTime pose_probe_last_time_{0};
    FrameGenPredictionMeter pose_probe_meter_;
    struct PoseProbeWindow {
        std::uint64_t calls{0};
        double call_ms_sum{0.0};
        double call_ms_max{0.0};
        std::uint64_t failed{0};  // failed, located no view, or no valid tracked pose
        std::uint64_t slow{0};
        std::uint64_t missed{0};  // never asked: its refresh long past, its space gone, or the lock busy
    };
    PoseProbeWindow pose_probe_window_;
    // Over-prediction dampening. The strength the last frame waited was
    // given (0 to 1, FrameGenDampeningSlew), its pose time, and the frames'
    // pose times by the display time told (their own mutex: PoseTimeFor is
    // asked from the game's locates, whatever else is held).
    double dampening_strength_{0.0};
    double dampening_last_ms_{0.0};
    XrTime last_pose_time_{0};
    bool logged_dampening_{false};
    bool logged_dampening_above_{false};
    mutable std::mutex pose_times_mutex_;
    FrameGenPoseTimes pose_times_;
    std::atomic<bool> pose_times_shift_{false};
    // When generation ran on the GPU: its start after the real frame's slot
    // was released and its end after the first generated slot was,
    // milliseconds, since the last summary (FrameGenGpu::LastGpuWindow).
    struct GpuDue {
        std::uint64_t submission{0};
        std::chrono::steady_clock::time_point real_due{};
        std::chrono::steady_clock::time_point generated_due{};
        std::chrono::steady_clock::time_point capture_pending_from{};
        std::chrono::steady_clock::time_point grant{};
        std::uint32_t lead{0};
        std::uint32_t deadline_lead{0};
        std::uint32_t multiplier{2};
        XrDuration period{0};
        bool moved_first{false};
        bool jit{false};
        bool hardware_flow{false};
    };
    std::deque<GpuDue> gpu_due_;
    std::vector<double> gpu_start_ms_;
    std::vector<double> gpu_done_ms_;
    // Analyses on the GPU (FrameGenGpu::TakeTimings): their newest capture's
    // end after the real frame's refresh was due, their length, and the
    // optical flow hardware's part, milliseconds, since the last summary.
    std::vector<double> capture_done_ms_;
    std::vector<double> analysis_ms_;
    std::vector<double> measure_lag_ms_; // an analysis' end after its newest capture's
    std::vector<double> ofa_ms_;
    // An analysis's end after its newest capture's, smoothed (milliseconds):
    // a real frame moved at its first refresh needs that much more lead.
    double analysis_lag_ms_{0.0};
    // Since the last summary: game waits held for its GPU, the game's
    // xrEndFrame time in EndFrame, the runtime's xrEndFrame time for frames
    // submitted (RuntimeEnd), the presenter thread's wait for the GPU lock to
    // write a frame, and the longest pause, milliseconds.
    std::vector<double> gpu_wait_ms_;
    std::vector<double> end_call_ms_;
    std::vector<double> runtime_end_ms_;
    // The runtime's xrWaitFrame time (RuntimeWait): beside runtime_end_ms_,
    // it tells a runtime pacing in xrEndFrame (PimaxXR's "Prefer framerate
    // over latency": no wait ever blocks) from a late caller.
    std::vector<double> runtime_wait_ms_;
    std::vector<double> synth_lock_ms_;
    // A runtime whose xrEndFrame holds each frame until its own slot
    // (PimaxXR with defer_frame_wait, as its async submission waits there)
    // holds its swapchain lock all that time, and the game's swapchain calls
    // wait for it. Its frames are then submitted shortly before the slot
    // A runtime holding frames in xrEndFrame until its refresh (PimaxXR with
    // "Prefer framerate over latency", or VDXR defer_frame_wait) (RuntimeEnd):
    // `runtime_end_window_` holds recent unheld paced xrEndFrame durations
    // after discarding startup warmup, `runtime_end_block_ms_` is their
    // rolling median, `runtime_end_return_` the last return, and
    // `runtime_end_margin_ms_` how long before the slot a frame goes.
    // `runtime_end_hold_ms_`: since the last summary, how long frames waited.
    void ResetRuntimeEndHoldLocked();
    void ResetRunningStartWindowLocked();
    double runtime_end_block_ms_{0.0};
    std::uint32_t runtime_end_block_samples_{0};
    std::uint32_t runtime_end_warmup_{0};
    std::deque<double> runtime_end_window_;
    std::uint32_t runtime_end_held_frames_{0};
    std::uint32_t runtime_end_held_without_shortening_{0};
    std::uint32_t runtime_end_shortened_samples_{0};
    bool runtime_end_barrier_confirmed_{false};
    bool runtime_end_fixed_cost_{false};
    XrDuration runtime_end_last_period_ns_{0};
    std::optional<double> last_runtime_wait_ms_;
    bool last_runtime_wait_immediate_{false};
    std::uint32_t runtime_wait_blocking_streak_{0};
    std::optional<std::chrono::steady_clock::time_point> runtime_end_return_;
    double runtime_end_margin_ms_{0.0};
    std::vector<double> runtime_end_hold_ms_;
    bool runtime_end_hold_{true}; // VECTORXR_FRAMEGEN_END_HOLD (on unless "off")
    bool logged_runtime_end_hold_{false};
    // RunningStart runtimes (e.g. VDXR default) block briefly in xrWaitFrame
    // (~15-20% of a refresh) and spend most of the refresh inside xrEndFrame
    // holding the swapchain mutex. Opening a bounded pre-end swapchain window
    // (< 31% of a refresh, well inside the RunningStart deadline and never
    // arming runtime_end_hold_) prevents 5-10 ms xrAcquireSwapchainImage stalls
    // on the application thread while keeping barrier shortening verified.
    double running_start_end_ms_{0.0};
    std::uint32_t running_start_warmup_{0};
    std::deque<double> running_start_end_window_;
    double running_start_window_ms_{0.0};
    double last_synth_motion_wait_ms_{0.0};
    std::uint32_t running_start_shortened_{0};
    std::uint32_t running_start_unshortened_{0};
    std::uint32_t running_start_wait_paced_streak_{0};
    bool running_start_barrier_confirmed_{false};
    bool running_start_fixed_cost_{false};
    double last_runtime_end_call_ms_{0.0};
    // Since the last summary, for the game's frames (ThreadedWaitLocked,
    // ThreadedEndJit):
    std::uint64_t told_lead_sum_{0};      // the leads told, summed
    std::uint64_t told_lead_frames_{0};   // the frames told one
    std::uint32_t told_lead_max_{0};      // the largest told
    std::vector<double> game_ahead_ms_;   // the time told past the runtime's own display time at the wait
    // game_ahead_ms_ from the presenter thread's last paced wait at any
    // age (measured in every window), and how many frames were told each
    // lead.
    std::vector<double> told_ahead_ms_;
    std::map<std::uint32_t, std::uint64_t> told_lead_counts_;
    std::vector<double> ahead_jitter_ms_; // that against the frame told before's, unless a pause came between
    std::vector<double> end_slack_ms_;    // the time to spare when the frame ended (negative: late)
    double last_ahead_ms_{0.0};           // the frame told last's game_ahead_ms_ sample...
    std::chrono::steady_clock::time_point last_ahead_at_{}; // ...and its wait's return (none: no sample)
    double pause_longest_ms_{0.0};
    std::uint32_t logged_pauses_{0};
    // Research capture: a file %LOCALAPPDATA%\VectorXR\framegen-capture.request
    // (checked once a second) writes the next real frames' inputs under
    // %LOCALAPPDATA%\VectorXR\captures (FrameGenGpu::DumpNextExecute):
    // kCaptureFrames of them, or as many as it says ("capture frames=7"),
    // with the game's motion vector images too for "motion=all" (every image
    // of the first frame dumped, then the one each frame's vectors are
    // thought to be in; at most once per frame directory). Under gpu_mutex_.
    static constexpr std::uint32_t kCaptureFrames = 5;
    // Starts a capture when the request is there; whether one is under way.
    bool CaptureUnderWay();
    // The next frame's directory (made here), and the frame counted.
    std::string NextCaptureDirectory();
    std::chrono::steady_clock::time_point last_capture_check_{};
    std::uint32_t capture_frames_{kCaptureFrames};
    std::uint32_t capture_frames_left_{0};
    std::uint32_t capture_index_{0};
    std::string capture_root_;
    bool capture_motion_{false};
    bool capture_motion_all_{false};                    // no copy of every image taken yet
    std::optional<std::uint32_t> capture_motion_armed_; // the directory (capture_index_) last armed
    // What a captured frame's presenter.txt and motion.txt say (Generate):
    // the presenter's view of the frame, and its engine motion record.
    struct CaptureNotes {
        std::uint64_t sequence{0};
        XrTime display_time{0};
        XrTime previous_time{0};
        XrDuration previous_interval{0};
        XrDuration period{0};
        XrSpace space{XR_NULL_HANDLE};
        std::uint32_t lead{0};
        FrameGenSynthesisMode mode{FrameGenSynthesisMode::kInterpolate};
        bool analyze{false};
        bool continuous{false};
        std::vector<FrameGenViewGeometry> declared; // the views as Frame Generation takes them
    };
    void WriteCaptureNotes(const std::string& directory, const CaptureNotes& notes);

    // Engine motion vectors (VECTORXR_FRAMEGEN_ENGINE_MV, read at Start;
    // NoteEngineMotion, CaptureEngineMotion). Under mutex_: the frame's
    // record and the frame before's, each with what its views' swapchains
    // had released then and whether its vectors were read (the census at its
    // end; from stage 2 their capture, at its end or at their release).
    struct EngineFrame {
        bool valid{false};
        FrameGenEngineMotionFrame frame;
        std::vector<std::uint32_t> color_index; // per view
        std::vector<std::uint32_t> depth_index;
        std::vector<std::uint64_t> color_releases;
        std::vector<std::uint64_t> vector_releases;
        std::vector<std::optional<std::uint32_t>> released; // the vectors' swapchain released one since the frame before
        std::vector<std::uint8_t> captured;
        bool cut{false}; // its appSpaceDeltaPose is a camera cut (FrameGenEngineCuts)
        // Generate's, once it generated from the frame (EngineGatesLocked):
        // the frame (PendingFrame::sequence), the gates holding its vectors
        // back, whether it came with a cut, a depth encoding change, a pause
        // or a new swapchain, Pivot's change to each view (record order) and
        // whether it moved since the frame before, and whether the frame may
        // calibrate (FrameGenViewRequest::engine_calibrate).
        std::uint64_t sequence{0};
        std::uint32_t gates{0};
        bool unsettled{false};
        std::vector<FrameGenPoseChange> pivot;
        bool pivot_moved{false};
        bool calibrate{false};
        // The poses the game rendered the frame before (its pair) with, per
        // view in record order, once paired: the next frame's lag test reads
        // them as the frame before the frame before.
        std::vector<FrameGenViewGeometry> paired_game;
    };
    // Stage 3 (VECTORXR_FRAMEGEN_ENGINE_MV=observe): the frame's requests ask
    // for its vectors' evidence where no gate holds them back
    // (FrameGenViewRequest::engine_motion), with the game's poses, and the
    // lag test's where both frames may calibrate and the head's turn changed
    // by 2 degrees a frame.
    void EngineRequestsLocked(const PendingFrame& frame, bool calibrate, std::vector<FrameGenViewSubmission>& submissions);
    // Stage 4: the frame's requests carry the application's movement since
    // the frame before (FrameGenViewRequest::app_delta) where its record is
    // paired with the frame before's, without a camera cut or FRAME_SKIP, and
    // every view carries the same: whatever the engine motion mode, as the
    // world's motion follows from it alone (the backend's
    // VECTORXR_FRAMEGEN_ENGINE_DELTA decides).
    void EngineDeltaLocked(const PendingFrame& frame, std::vector<FrameGenViewSubmission>& submissions);
    // The census jobs for `frame`'s views (stage 0: every image, sampled at
    // its end; stage 2 captures too, CaptureEngineMotion chooses), with each
    // view's color request.
    void EngineJobsLocked(const EngineFrame& frame, std::vector<FrameGenMotionJob>& jobs,
                          std::vector<FrameGenViewRequest>& color) const;
    // A pause, an abandoned frame or a swapchain gone: the records are not a
    // frame's and the one before's any more, nor are the motion targets.
    void ForgetEngineFramesLocked();
    // Stage 5, at a config reload (Configure): VECTORXR_FRAMEGEN_ENGINE_MV
    // (observe or assist, and lead in a session started at assist or lead;
    // another mode waits for the next session) and the filters' and tint's
    // switches as the research switches name them now.
    void ReconfigureEngineLocked(FrameGenEngineMode mode, bool filter, bool cockpit, bool tint);
    FrameGenEngineMode engine_requested_{FrameGenEngineMode::kOff};
    // Stage 2: the image a frame's vectors are taken from
    // (VECTORXR_FRAMEGEN_ENGINE_MV_IMAGE=released|color|depth|0|1|2; none:
    // auto, the census worker's tracker), and per view whether they were
    // captured at their release since the last frame's end (CaptureOnRelease):
    // its end captures the others.
    std::optional<FrameGenEngineImageTracker::Hypothesis> engine_image_;
    std::vector<std::uint8_t> engine_released_;
    // Stage 2: a frame of this session came with motion vectors the layer
    // reads (not through the Direct3D 11 bridge, nor through the Vulkan
    // bridge before its swapchains settled): only then are the backend's raw
    // fields made.
    bool engine_capturable_{false};
    EngineFrame engine_frame_;
    EngineFrame engine_previous_;
    // The census worker, while a session's backend reads motion vectors.
    std::shared_ptr<FrameGenEngineCensusWorker> engine_worker_;
    std::uint64_t engine_noted_{0};   // records handed over this session
    std::uint64_t engine_invalid_{0}; // structures with problems among them
    std::uint64_t engine_census_after_{0}; // the newest census taken from the backend (under gpu_mutex_)
    std::size_t engine_notes_logged_{0};
    bool logged_engine_failure_{false};
    bool logged_engine_bridged_{false};
    // Stage 9: the session's bridge as its newest record said, how the
    // Vulkan bridge's vectors are read (VECTORXR_FRAMEGEN_ENGINE_BRIDGE, read
    // at Start), and whether its first such record was logged.
    FrameGenEngineBridge engine_bridge_{FrameGenEngineBridge::kNone};
    FrameGenEngineBridgeMode engine_bridge_mode_{FrameGenEngineBridgeMode::kReleased};
    bool logged_engine_bridge_read_{false};
    // A Vulkan-bridged session reads its vectors only once the game made no
    // swapchain for kFrameGenEngineSettleSeconds.
    bool EngineBridgeSettledLocked() const;
    // Stage 9, per view: its newest census at a frame's end found every image
    // it read exactly zero everywhere in the view's region (none: no census
    // yet), for G10; the first frame it held back is logged.
    std::vector<std::optional<bool>> engine_empty_;
    bool logged_engine_one_eye_{false};
    // Stage 3, under mutex_: the backend's validator as last read
    // (CaptureEngineMotion), its decisions logged, its totals at the last
    // summary, and whether the game's prior (FrameGenEnginePriorFor) was
    // looked for.
    FrameGenEngineValidation engine_validation_;
    std::uint32_t engine_decisions_logged_{0};
    FrameGenEngineValidation engine_validation_logged_;
    bool engine_prior_checked_{false};
    // Stage 4, under mutex_: the backend's world delta calibration as last
    // read (after each Execute), its decisions logged, and its totals at the
    // last summary.
    FrameGenWorldDeltaStatus world_delta_;
    std::uint32_t world_delta_decisions_logged_{0};
    FrameGenWorldDeltaStatus world_delta_logged_;
    // The frame gates (stage 1), under mutex_: a record as the gates read it
    // (none: no record), and the gates for the frame Generate generates
    // from (`flipped`: a view's depth was decoded as the frame before
    // described it): counted for the summary, kept with the frame's record
    // (the next frame pairs with it, motion.txt), and whether the frame may
    // calibrate.
    std::optional<FrameGenEngineGateRecord> EngineGateRecordLocked(const EngineFrame& frame) const;
    bool EngineGatesLocked(const XrCompositionLayerProjection& projection, const PendingFrame& frame,
                           const FrameGenEngineGateRecord* record, const FrameGenEngineGateRecord* previous,
                           const FrameGenEngineGateFacts& facts, bool flipped);
    // The summary's engine motion line (engine_window_ over `seconds`), when
    // the layer hands records over or depth was decoded as another frame
    // described it.
    void LogEngineSummaryLocked(double seconds);
    // Research switches read at Start (ReadResearchSwitch).
    // VECTORXR_FRAMEGEN_DEPTH_ENCODING_CHECK=1: a view whose depth was decoded
    // as the frame before described it (the first frame after a game changes
    // its nearZ) is generated without depth. VECTORXR_FRAMEGEN_ENGINE_CUTS=1:
    // nothing is generated across a camera cut (G6).
    bool depth_encoding_check_{false};
    bool engine_cuts_{false};
    bool research_file_{false}; // a switch of this session came from the research file
    // Stage 5 (FrameGenTuning::engine_filter, engine_cockpit, engine_tint):
    // VECTORXR_FRAMEGEN_ENGINE_FILTER=1, _COCKPIT=1 and _TINT=1, read at Start
    // and again at each config reload (Configure) with
    // VECTORXR_FRAMEGEN_ENGINE_MV: a session started observing or assisting
    // takes either of the two from its next real frame on, so a flight
    // compares them without a restart. The mode the session started in sets
    // the flow's level (FrameGenTuning::hardware_level): switching never
    // changes it.
    bool engine_filter_{false};
    bool engine_cockpit_{false};
    bool engine_tint_{false};
    // Research (FrameGenTuning::flow_view_fine): the Flow view tints
    // sub-pixel motion, with VECTORXR_FRAMEGEN_SYNTH_FLOW_VIEW=fine, read at
    // Start and at each config reload.
    bool flow_view_fine_{false};
    // Edge fill (FrameGenSettings::edge_fill): degrees each margin reaches
    // past the frame's edge, horizontally and vertically; research
    // VECTORXR_FRAMEGEN_EDGE_FILL=h[,v] changes them, read at Start and at
    // each config reload.
    std::array<float, 2> edge_fill_degrees_{kFrameGenEdgeFillHorizontalDegrees, kFrameGenEdgeFillVerticalDegrees};
    // Sharpening & Color (SetOutputColor), and whether the backend gives it
    // to the eyes it composes just in time (latched with jit_).
    FrameGenColor output_color_;
    bool output_color_capable_{false};
    // Research (the head-motion shimmer diagnosis, D): where extrapolated
    // frames' eyes go (FrameGenPredictEye; VECTORXR_FRAMEGEN_SYNTH_EYE), read
    // at Start.
    FrameGenEyePrediction eye_prediction_;
    // Stage 6 (FrameGenTuning::engine_predicate, engine_interpolate), read at
    // Start: VECTORXR_FRAMEGEN_ENGINE_PREDICATE=0 and
    // VECTORXR_FRAMEGEN_ENGINE_INTERPOLATE=lead. A session in Lead holds the
    // vectors at Assist until their verdicts let them lead
    // (engine_lead_, fed in CaptureEngineMotion and Generate); the first
    // frame they lead is logged once. A config reload into Lead starts it over.
    bool engine_predicate_{true};
    bool engine_interpolate_{false};
    // Stage 7 (FrameGenTuning::engine_map, engine_map_reuse, engine_reach),
    // read at Start: VECTORXR_FRAMEGEN_ENGINE_MAP=separate|merged, _MAP_REUSE=1
    // and _REACH (1 to 2).
    FrameGenEngineMap engine_map_{FrameGenEngineMap::kOff};
    bool engine_map_reuse_{false};
    float engine_reach_{1.0f};
    // Stage 8 (FrameGenTuning::engine_visibility, engine_visibility_synthesis,
    // engine_bidir), read at Start: VECTORXR_FRAMEGEN_ENGINE_VISIBILITY=1 (or
    // =merge: the first alone) and VECTORXR_FRAMEGEN_ENGINE_BIDIR=1.
    bool engine_visibility_{false};
    bool engine_visibility_synthesis_{false};
    bool engine_bidir_{false};
    FrameGenEngineLeadControl engine_lead_;
    bool logged_engine_lead_{false};
    FrameGenEngineMode engine_started_{FrameGenEngineMode::kOff};
    FrameGenEngineCuts engine_cut_window_;
    bool logged_engine_cut_{false};
    // Per view: the encoding its latest depth capture was decoded with, until
    // Generate checks it.
    std::vector<std::optional<FrameGenDepthEncoding>> depth_decoded_;
    // When the game last made a swapchain, and totals_.app_frames then (G8).
    std::optional<std::chrono::steady_clock::time_point> swapchain_created_at_;
    std::uint64_t swapchain_created_frame_{0};
    // Since the last summary: real frames generated from, those whose record
    // had a structure on every view, frames each gate held back, frames whose
    // depth was decoded as another frame described it, camera cuts among the
    // records, frames Pivot's change moved in, and frames that may calibrate;
    // frames no gate held back, and those of them whose vectors were read on
    // every view (stage 2: captured); frames of a session in Lead on the
    // engine path, those the vectors led, those held at Assist, those led
    // with the optical flow hardware chosen (idle), and the times the
    // vectors were held at Assist (stage 6); frames written past one interval
    // of their real frame (stage 7, FrameGenTuning::engine_reach).
    struct EngineWindow {
        std::uint64_t frames{0};
        std::uint64_t structs{0};
        std::array<std::uint64_t, kFrameGenEngineGateCount> gated{};
        std::uint64_t flips{0};
        std::uint64_t cuts{0};
        std::uint64_t pivot_moving{0};
        std::uint64_t calibrate{0};
        std::uint64_t open{0};
        std::uint64_t captured{0};
        std::uint64_t lead_frames{0};
        std::uint64_t led{0};
        std::uint64_t held_at_assist{0};
        std::uint64_t hardware_idle{0};
        std::uint64_t demotions{0};
        std::uint64_t reached{0};
    };
    EngineWindow engine_window_;
    // Timed: teardown never waits on them for long (LockForTeardown).
    std::timed_mutex submit_mutex_;      // presenter-thread submissions vs output swapchain calls
    std::atomic<GameContextLock*> game_context_lock_{nullptr}; // SetGameContextLock
    std::timed_mutex gpu_mutex_;         // the GPU backend (Track, Capture, Execute, WaitIdle, Forget, Reset)
    double gpu_ms_{-1.0};                // last generation GPU time, read without the backend
    // The GPU did not finish this session's Frame Generation work before
    // teardown: swapchains it may still use are never reported idle.
    bool gpu_stalled_{false};
};

} // namespace depthxr
