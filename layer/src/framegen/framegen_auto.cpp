#include "depthxr/framegen_auto.h"

#include <algorithm>
#include <array>
#include <cstdio>

namespace depthxr {
namespace {

using Clock = std::chrono::steady_clock;
using framegen_auto::kLateFactor;
using framegen_auto::kMaxMultiplier;
using framegen_auto::kProbeReach;
using framegen_auto::RatePerSecond;
using framegen_auto::RateSince;

constexpr int kAutoMaxBackoffDoublings = 3; // 10 s, 20 s, 40 s, 80 s
// A lower-multiplier probe starts from a steady game. Let its one-off
// transition settle briefly, then judge its actual cadence rather than
// spending the full engagement warmup on an unsustainable rate.
constexpr std::chrono::milliseconds kAutoProbeSettle{250};
// ...and judges it on this many frames at least (a slow game's half second
// holds few: a 4x -> 3x probe at 90 Hz about fifteen).
constexpr std::size_t kAutoProbeJudgedFrames = 16;
// The measures of the game's work per frame differ by this much from one
// second to the next for nothing (FullRateVeto).
constexpr double kAutoLoadNoiseMs = 0.5;
// Auto stays at full rate this long after inline cycles kept starting late.
constexpr std::chrono::seconds kInlineHold{60};

std::string MultiplierText(std::uint32_t multiplier) {
    return std::to_string(multiplier) + "x";
}

std::string Number(double value, int decimals) {
    char buffer[32];
    std::snprintf(buffer, sizeof(buffer), "%.*f", decimals, value);
    return buffer;
}

// The median of the first (up to 32) values.
double Median(std::span<const double> values) {
    std::array<double, 32> copy{};
    const std::size_t count = std::min(values.size(), copy.size());
    std::copy_n(values.begin(), count, copy.begin());
    std::nth_element(copy.begin(), copy.begin() + count / 2, copy.begin() + count);
    return copy[count / 2];
}

} // namespace

namespace framegen_auto {

double RatePerSecond(std::deque<Clock::time_point>& stamps, Clock::time_point now) {
    while (!stamps.empty() && now - stamps.front() > std::chrono::seconds(1)) {
        stamps.pop_front();
    }
    if (stamps.size() < 2) {
        return 0.0;
    }
    const double span = std::chrono::duration<double>(stamps.back() - stamps.front()).count();
    return span > 0.0 ? static_cast<double>(stamps.size() - 1) / span : 0.0;
}

double RateSince(std::deque<Clock::time_point>& stamps, Clock::time_point now, Clock::time_point since) {
    RatePerSecond(stamps, now);
    const auto first = std::upper_bound(stamps.begin(), stamps.end(), since);
    const auto count = stamps.end() - first;
    if (count < 2) {
        return 0.0;
    }
    const double span = std::chrono::duration<double>(stamps.back() - *first).count();
    return span > 0.0 ? static_cast<double>(count - 1) / span : 0.0;
}

} // namespace framegen_auto

FrameGenAutoLoad FrameGenAutoLoad::Of(bool threaded, std::span<const double> own_ms, std::span<const double> pending_ms,
                                      std::size_t samples) {
    // What the game's frames cost, as far as the layer can see it without
    // reading the game: two times, both taken while the game is held at the
    // multiplier.
    //   own_ms: from one of its waits to the next, the cadence's holds left
    //     out. On the thread that waits this is the whole of its frame, GPU
    //     waits included where the engine waits for its GPU.
    //   pending_ms: from a frame's end to its views' capture having run on
    //     the GPU. The capture is queued behind the frame's own GPU work, so
    //     this is how long that work was still outstanding when the frame
    //     ended.
    // What they say about the frame time the game would have at a lower
    // multiplier is limited, and Auto uses them only as far as it goes:
    //   - Released, a frame takes at least own_ms if the game does the same
    //     work per frame. It need not: a game stepping its simulation by
    //     elapsed time does more per frame the slower it is held, a frame
    //     limiter's sleep counts as work, and a CPU or GPU that clocks down
    //     under a light load makes held frames slower than released ones.
    //     All of these make own_ms too high, none too low: a probe is not
    //     tried where own_ms alone is out of reach (ProbeInReach), as before.
    //   - pending_ms is latency, not service time. It equals the frame's GPU
    //     time only if that work started when the frame ended and nothing
    //     else ran: work the engine submitted earlier in the frame is not in
    //     it (too low), and Frame Generation's own passes, the runtime's
    //     compositor, a bridge's copy or frames queued ahead are (too high).
    //     A constant delay reads the same as a GPU at its limit, so it never
    //     refuses a probe by its size: a game with 17 ms of it at 90 Hz may
    //     hold full rate.
    //   - If both were what they seem, the released frame would take between
    //     the larger of the two (a pipelined engine) and their sum (one that
    //     does not overlap them).
    // So: (1) Sizes are compared only with themselves. Full rate that was
    // tried and failed at a measured load is not probed again while neither
    // measure has come down since (FullRateVeto): whatever the numbers mean,
    // they meant the same when it failed. That memory runs out, and a probe
    // that holds clears it. (2) An early probe down from 3x or 4x needs both
    // measures and even their sum inside the lower step (OnFrame); wrong, it
    // costs one failed probe. Where a measure is missing or the reading is
    // uncertain, probing by the back-off stays.
    FrameGenAutoLoad load;
    if (!threaded) {
        return load;
    }
    const std::size_t busy = std::min<std::size_t>(own_ms.size(), 32);
    if (busy >= std::max<std::size_t>(samples, 1)) {
        load.busy = true;
        load.own_ms = Median(own_ms);
    }
    const std::size_t pending = std::min<std::size_t>(pending_ms.size(), 32);
    if (load.busy && pending >= 8) {
        load.pending = true;
        load.pending_ms = Median(pending_ms);
    }
    return load;
}

std::string FrameGenAutoLoad::Text() const {
    if (!busy) {
        return "the game's work not measured";
    }
    return Number(own_ms, 1) + " ms own time" +
           (pending ? " and " + Number(pending_ms, 1) + " ms GPU pending a frame" : std::string(" a frame"));
}

void FrameGenAutoController::SetPolicy(const Policy& policy) {
    policy_ = policy;
    probe_backoff_ = policy.initial_backoff;
}

void FrameGenAutoController::SetDynamicPolicy(const FrameGenDynamicPolicy& policy) {
    dynamic_ = policy;
    halving_hold_ = policy.hold;
}

void FrameGenAutoController::OnFrameUnjudged(TimePoint now, bool idle) {
    last_app_end_ = now;
    ClearCadence();
    if (idle) {
        below_since_.reset();
    }
}

void FrameGenAutoController::OnChange(TimePoint now) {
    changed_at_ = now;
    ClearCadence();
}

void FrameGenAutoController::OnSwapchainChange(TimePoint at) {
    if (swapchain_changed_at_ == TimePoint{} || at - swapchain_changed_at_ > rules_.swapchain_settle) {
        swapchain_churn_since_ = at;
    }
    swapchain_changed_at_ = at;
}

void FrameGenAutoController::Reenable() {
    // What Auto stepped up for (a hitch, a mode switch, a scene since left)
    // says nothing about the game now, and turning Frame Generation off and
    // on is how a user asks for a fresh look (Star Citizen, 2026-11-21: three
    // presses each engaged again at 4x, with the 80 s back-off still
    // running). As a session starts: full rate, the first back-off, no probe
    // pending, no full-rate hold. The cadence is cleared and the change
    // settles by OnChange, called beside this. The video memory ceiling and
    // its recoveries stay (the presenter's): they follow the process's
    // budget, not the game's pace. An automatic retry after a pause does not
    // come here.
    multiplier_ = 1;
    probing_ = false;
    probe_from_ = 0;
    probe_started_at_ = {};
    probe_backoff_ = policy_.initial_backoff;
    probe_not_before_ = {};
    late_at_ceiling_since_.reset();
    inline_hold_until_.reset();
    halving_hold_until_.reset();
    halving_hold_ = dynamic_.hold;
    no_projection_ = false;
    below_since_.reset();
    fill_below_since_.reset();
    disturbed_at_ = {};
    disturbance_ = Cause::kSustained;
    disturbance_text_.clear();
    transient_step_at_ = {};
    full_rate_failures_.clear();
    full_rate_failed_ = 0;
    full_rate_unmeasured_.reset();
    veto_logged_ = false;
    probe_load_ = {};
    probe_early_ = false;
    early_blocked_ = false;
}

void FrameGenAutoController::ResetSession() {
    multiplier_ = 1;
    ClearCadence();
    last_app_end_.reset();
    changed_at_ = {};
    probe_not_before_ = {};
    probe_backoff_ = policy_.initial_backoff;
    probing_ = false;
    late_at_ceiling_since_.reset();
    no_projection_ = false;
    below_since_.reset();
    disturbed_at_ = {};
    disturbance_ = Cause::kSustained;
    disturbance_text_.clear();
    transient_step_at_ = {};
    full_rate_failures_.clear();
    full_rate_failed_ = 0;
    full_rate_unmeasured_.reset();
    veto_logged_ = false;
    probe_load_ = {};
    probe_early_ = false;
    early_blocked_ = false;
    swapchain_changed_at_ = {};
    swapchain_churn_since_ = {};
    inline_hold_until_.reset();
    halving_hold_until_.reset();
    halving_hold_ = dynamic_.hold;
}

FrameGenAutoController::Decision FrameGenAutoController::OnFrame(const Frame& frame) {
    const TimePoint now = frame.now;
    const std::int64_t period = frame.period;
    Decision decision;
    std::vector<std::string>& log = decision.log;
    if (frame.memory_pressure && multiplier_ > frame.memory_ceiling) {
        // Paging makes the game late too, and reading that as a reason to
        // step up allocates more output images and compounds it: near the
        // budget, at most the presenter's ceiling (EnsureOutputs frees the
        // sets above it).
        const std::uint32_t before = multiplier_;
        multiplier_ = frame.memory_ceiling;
        probing_ = false;
        changed_at_ = now;
        last_app_end_ = now;
        ClearCadence();
        log.push_back("Frame Generation automatic multiplier " + MultiplierText(before) + " -> " +
                      MultiplierText(multiplier_) +
                      ": process video memory is near its budget; it stays at most this until video memory "
                      "frees up.");
        decision.log_memory_budget = true;
        return decision;
    }
    // The runtime holds the frames presented to half its refresh rate (or
    // less), shown by the presenter thread's waits at this multiplier, and
    // reports the refresh period: every engaged frame then takes twice its
    // refreshes and reads as late, and stepping up only slows the game more
    // (Pimax Play's smoothing held a game it let run at 36 fps to 9 at 4x,
    // the output still 36). Engaged gains nothing while that lasts: back to
    // full rate, frames pass straight through as Dynamic stands down, and
    // stay so while the runtime halves. One reporting the period it holds
    // frames to times the game's frames by it (the game grid): they read as
    // late only where the game misses that rate, and the generated frames
    // between still fill every refresh the runtime takes.
    if (frame.runtime_halving && frame.halving_confirmed_at && *frame.halving_confirmed_at > changed_at_ &&
        multiplier_ > 1 && frame.game_grid < frame.refresh_period + frame.refresh_period / 2) {
        const std::uint32_t before = multiplier_;
        const std::chrono::milliseconds hold = halving_hold_;
        multiplier_ = 1;
        probing_ = false;
        halving_hold_until_ = now + hold;
        halving_hold_ = std::min(halving_hold_ * 2, dynamic_.hold_max);
        changed_at_ = now;
        last_app_end_ = now;
        ClearCadence();
        log.push_back("Frame Generation automatic multiplier " + MultiplierText(before) + " -> full rate: " +
                      framegen_auto::kHalvingStandDown + "; frames pass straight through, retrying in " +
                      Number(std::chrono::duration<double>(hold).count(), 0) + " s.");
        return decision;
    }
    // A frame without a projection layer (a loading screen, a menu, a game's
    // theater mode: its quads are shown as they are and nothing is generated)
    // says nothing about what the game needs for its 3D frames. Counted, its
    // lateness stepped Auto up for the stretch and for the back-off after it
    // (Star Citizen, 2026-11-21: each of four switches to theater mode and
    // back cost a step to 3x and 80 s at 24 fps; Starfield's steps to 3x each
    // followed a stretch of them). While they last Auto neither steps up nor
    // probes, and a probe under way is not judged. The first frame with a
    // projection layer again starts the cadence afresh at the multiplier Auto
    // had, settling as after any change: the game returning from a menu makes
    // swapchains and warms up again, and the scene it returns to is most
    // often the one it left.
    if (!frame.renderable) {
        disturbed_at_ = now;
        disturbance_ = Cause::kModeSwitch;
        disturbance_text_ = "frames without a projection layer";
    }
    if (rules_.cadence_filter && !frame.renderable) {
        decision.left_no_projection = true;
        no_projection_ = true;
        last_app_end_ = now;
        ClearCadence();
        late_at_ceiling_since_.reset();
        below_since_.reset();
        return decision;
    }
    if (no_projection_) {
        no_projection_ = false;
        changed_at_ = now;
        last_app_end_ = now;
        ClearCadence();
        below_since_.reset();
        return decision;
    }
    // A profile's lowest rate (autoLowestRate): Auto never stands by for a
    // game that keeps up, and never probes below it (spinfusor_, 2026-11-21:
    // "FG turns off too soon (when the game frame rate is 65) but it causes
    // stutter", on a 72 Hz headset). At once, without the settle or a late
    // share: there is nothing to judge. The two holds at full rate stay (a
    // runtime at half rate, inline cycles that start late): generating gains
    // nothing in either, and each ends by itself. Not for Dynamic run as Auto.
    const std::uint32_t lowest = frame.lowest_setting >= 2
                                     ? std::min<std::uint32_t>(frame.lowest_setting,
                                                               std::max<std::uint32_t>(frame.memory_ceiling, 2u))
                                     : 1u;
    // Nor near the video memory budget, where Auto does not engage either:
    // generating needs output images.
    if (multiplier_ < lowest && !frame.memory_pressure && !(inline_hold_until_ && now < *inline_hold_until_) &&
        !(frame.runtime_halving && halving_hold_until_ && now < *halving_hold_until_)) {
        const std::uint32_t from = multiplier_;
        multiplier_ = lowest;
        probing_ = false;
        // What full rate's probes kept (a probe under way, a failure not yet
        // measured, a refusal logged) is not this engagement's.
        full_rate_unmeasured_.reset();
        veto_logged_ = false;
        changed_at_ = now;
        last_app_end_ = now;
        ClearCadence();
        below_since_.reset();
        late_at_ceiling_since_.reset();
        log.push_back("Frame Generation automatic multiplier " +
                      (from == 1 ? std::string("full rate") : MultiplierText(from)) + " -> " +
                      MultiplierText(multiplier_) + " (the profile's lowest rate).");
        return decision;
    }
    // Frames right after a change (a new multiplier, engaging, new output
    // images) carry its one-off cost and say nothing about the app. Probes
    // start from an already steady game: after a shorter transition, eight
    // actual frames still have to establish persistent lateness before the
    // old multiplier is restored. Capture latency alone cannot tell whether
    // the game has the throughput for the lower multiplier.
    // Only the probe's own switch: a change since (new settings, the
    // runtime's clock recovering, new output images) settles in full.
    const bool probe_switch = probing_ && changed_at_ == probe_started_at_;
    const auto settle = probe_switch ? std::min(policy_.settle, kAutoProbeSettle) : policy_.settle;
    // An engaged frame should take N refreshes; a passed-through one, one.
    // One refresh, not the period reported, where that only echoed the
    // game's own frame interval (SteamVR with Pimax's headset driver; the
    // frame's wait showed it, FrameGenPresenter::NoteRuntimeHalvingLocked):
    // judged against its own interval a slow game would never read as late,
    // and Auto would never engage for it. A period the runtime holds frames
    // to stays what a passed-through frame is judged by.
    const std::int64_t cadence_period = !frame.engaged && frame.period_echoed && frame.refresh_period > 0
                                            ? std::min(period, frame.refresh_period)
                                            : period;
    // A gap that is not the game's pace (as the lead and Dynamic take it).
    const bool after_pause = last_app_end_ && now - *last_app_end_ > std::chrono::nanoseconds(frame.pause_limit);
    // The game made or destroyed a swapchain, and has not been doing so for
    // longer than a mode switch takes (swapchain_churn_max).
    const bool swapchain_fresh = swapchain_changed_at_ != TimePoint{} && swapchain_changed_at_ <= now &&
                                 now - swapchain_churn_since_ <= rules_.swapchain_churn_max;
    if (last_app_end_ && now - changed_at_ >= settle) {
        const double multiplier = frame.engaged ? static_cast<double>(frame.multiplier) : 1.0;
        const auto expected =
            std::chrono::nanoseconds(static_cast<std::int64_t>(cadence_period * multiplier * kLateFactor));
        const auto took = now - *last_app_end_;
        const bool late = took > expected;
        // Nor does the first frame after a pause (pause_limit), or one late
        // while the game made or destroyed a swapchain: a hitch's one long
        // frame among the few a second holds after it reads as a large late
        // share, and a mode switch's stall is not load.
        const bool swapchain = swapchain_fresh && swapchain_changed_at_ + rules_.swapchain_settle >= *last_app_end_;
        // What a step up soon after is put down to (its cause).
        if (late && swapchain) {
            disturbed_at_ = now;
            disturbance_ = Cause::kModeSwitch;
            disturbance_text_ = "the game made or destroyed a swapchain";
        } else if (late && (after_pause || static_cast<double>(took.count()) >
                                               rules_.long_frame * static_cast<double>(cadence_period) * multiplier)) {
            disturbed_at_ = now;
            disturbance_ = Cause::kTransient;
            disturbance_text_ = "a frame of " + Number(std::chrono::duration<double>(took).count(), 2) + " s";
        }
        if (rules_.cadence_filter && late && (after_pause || swapchain)) {
            (after_pause ? decision.left_pause : decision.left_swapchain) = true;
        } else {
            cadence_.push_back({now, late, late && frame.started_late});
            ++judged_frames_;
            judged_time_ += took;
        }
    }
    last_app_end_ = now;
    while (!cadence_.empty() && (now - cadence_.front().time > std::chrono::seconds(6) || cadence_.size() > 4096)) {
        cadence_.pop_front();
    }
    if (now - changed_at_ < settle) {
        return decision;
    }
    std::size_t recent = 0, recent_late = 0, recent_started_late = 0, steady = 0, steady_late = 0;
    for (const Cadence& entry : cadence_) {
        if (now - entry.time <= std::chrono::seconds(1)) {
            ++recent;
            recent_late += entry.late ? 1 : 0;
            recent_started_late += entry.started_late ? 1 : 0;
        }
        if (now - entry.time <= policy_.steady) {
            ++steady;
            steady_late += entry.late ? 1 : 0;
        }
    }
    // ...and the probe is judged once it has a quarter of the configured
    // settle's frames past that (500 ms by default) and kAutoProbeJudgedFrames
    // of them, or the configured settle has passed (a slow game), never on
    // the first eight: a few late frames in a row as the short settle ends
    // (a transition not quite over) made half of those late and failed a
    // probe the game then held.
    const auto since_switch = now - changed_at_;
    const bool judged = !probe_switch || (since_switch >= settle + policy_.settle / 4 &&
                                          (cadence_.size() >= kAutoProbeJudgedFrames || since_switch >= policy_.settle));
    const std::uint32_t before = multiplier_;
    const auto load_of = [&](std::size_t samples = 8) {
        return FrameGenAutoLoad::Of(frame.threaded, frame.own_ms, frame.pending_ms, samples);
    };
    // Full rate failed with the presenter thread stopped: the load it failed
    // at is the game's once it is held again and settled.
    // With both measures: remembered on the game's own time alone, a failure
    // would refuse probes whatever its GPU work did since. Only where none
    // comes (reach_measure_wait) is the own time enough. Back at full rate
    // before it was measured (a hold, a probe), there is nothing to measure:
    // a later engagement is not this failure.
    if (full_rate_unmeasured_ && multiplier_ < 2) {
        full_rate_unmeasured_.reset();
    } else if (full_rate_unmeasured_ && frame.threaded) {
        const FrameGenAutoLoad load = load_of(16);
        if (load.busy && (load.pending || now - *full_rate_unmeasured_ >= rules_.reach_measure_wait)) {
            NoteFullRateFailure(load, *full_rate_unmeasured_);
            full_rate_unmeasured_.reset();
        }
    }
    // A halving hold ends early where the game's own waits clear the report.
    // Only waits asked for well within a refresh, or released at the next
    // one, can (FrameGenPresenter::NoteRuntimeHalvingLocked): a game taking
    // longer than a refresh for every frame, the kind Auto engages for,
    // gives none that do, and its hold runs out before the presenter
    // thread's waits judge the runtime again.
    const bool held = (inline_hold_until_ && now < *inline_hold_until_) ||
                      (frame.runtime_halving && halving_hold_until_ && now < *halving_hold_until_);
    bool gave_up_inline = false;
    bool late_at_ceiling = false;
    bool probe_failed = false;
    bool probe_early = false;
    bool recheck = false;
    const std::chrono::milliseconds backoff_before = probe_backoff_;
    std::chrono::duration<double> left_ceiling_after{}; // for the log: a probe down from there
    const double reach_share = dynamic_.stay_above - kProbeReach;
    // At full rate a frame is late only past 1.25 refreshes: a game running
    // at 80 to 99% of the refresh rate never is, and Auto stood by while it
    // dropped a refresh several times a second (Star Citizen on a 72 Hz
    // headset, 2026-11-21: 53 to 67 fps for six minutes with 30 s of
    // generated frames, "the application holds full refresh"). As Dynamic
    // engages: the game's rate below its share of the refresh rate for its
    // time without a break, on the period a passed-through frame is judged
    // by. A probe at full rate holds only above Dynamic's higher share, so a
    // game hovering at the threshold stays engaged once it was: its probes
    // fail and back off, instead of holding for a while and engaging again.
    // A pause is not the game's rate.
    bool below = false;
    std::string below_text; // for the log
    if (rules_.engage_below && multiplier_ == 1 && cadence_period > 0 && !after_pause) {
        const double refresh = 1e9 / static_cast<double>(cadence_period);
        const double limit = (probing_ ? dynamic_.stay_above : dynamic_.engage_below) * refresh;
        const double rate = frame.app_frames ? RateSince(*frame.app_frames, now, changed_at_ + settle) : 0.0;
        // Frames stalled around a swapchain change are left out of the late
        // share (cadence_filter) and are not the game's rate either: it is
        // judged again once they have left the second the rate is taken
        // over. Without this a switch of modes at full rate read as a game
        // below the refresh rate and engaged 2x.
        const bool switching = rules_.cadence_filter && swapchain_fresh &&
                               now - swapchain_changed_at_ <= rules_.swapchain_settle + std::chrono::seconds(1);
        if (!judged || switching || !(rate > 0.0 && rate < limit)) {
            // (A probe's first frames carry its switch: its rate counts from
            // where its late share is judged.)
            below_since_.reset();
        } else if (!below_since_) {
            below_since_ = now;
        } else if (judged && now - *below_since_ >= dynamic_.engage_after) {
            below = true;
            below_text = "the game ran at " + Number(rate, 1) + " fps, below " + Number(limit, 1) + " of " +
                         Number(refresh, 1) + ", for " +
                         Number(std::chrono::duration<double>(now - *below_since_).count(), 1) + " s";
        }
    } else {
        below_since_.reset();
    }
    // More than 30% of the last second's frames missed the cadence: step up.
    // At 3x or higher with threaded pacing, a GPU-bound game holding ~25-29 fps
    // at 90 Hz (3.1-3.6 refreshes average) can exhibit quantized (3,3,3,4)-slot
    // beat frames exceeding 3 * 1.25 refreshes even though its sustained rate is
    // well above the 1/(multiplier * kLateFactor) threshold (24 fps at 90 Hz)
    // and closer to 3x (30 fps) than 4x (22.5 fps). Require the 1 s rolling rate
    // to actually fall below refresh / (multiplier * kLateFactor) before escalating 3x -> 4x.
    // Where every refresh between real frames is generated for its own time
    // (fill_hold), the same holds from 2x and for probes: a game at 40 fps
    // takes two refreshes for most frames and three for the rest, every
    // refresh shows a new image either way, and 3x would only hold it to 30.
    const bool fill = rules_.fill_hold && frame.threaded && frame.fills_gaps && multiplier_ >= 2;
    bool keeps_rate = false;
    bool short_of_margin = false;
    double engaged_rate = 0.0; // for the log
    if ((fill || (rules_.cadence_filter && frame.threaded && !probing_ && multiplier_ >= 3)) && frame.app_frames &&
        cadence_period > 0) {
        engaged_rate = RateSince(*frame.app_frames, now, changed_at_ + settle);
        const double refresh = 1e9 / static_cast<double>(cadence_period);
        const double min_hold_rate = refresh / (static_cast<double>(multiplier_) * kLateFactor);
        keeps_rate = engaged_rate >= min_hold_rate;
        // A probe about to be kept: only for a game that averaged a little
        // more over it (fill_margin).
        const double took = std::chrono::duration<double>(judged_time_).count();
        const double average = took > 0.0 ? static_cast<double>(judged_frames_) / took : 0.0;
        if (fill && probing_ && judged && now - changed_at_ >= policy_.probe_confirm &&
            average < min_hold_rate * rules_.fill_margin) {
            short_of_margin = true;
            below_text = "the game averaged " + Number(average, 1) + " fps over " +
                         Number(std::chrono::duration<double>(now - changed_at_).count(), 0) + " s, less than " +
                         Number(min_hold_rate * rules_.fill_margin, 1);
        }
    }
    bool late_share = judged && recent >= 8 && recent_late * 10 > recent * 3 && !keeps_rate;
    if (!fill || !late_share) {
        fill_below_since_.reset();
    } else {
        if (!fill_below_since_) {
            fill_below_since_ = now;
        }
        late_share = now - *fill_below_since_ >= rules_.fill_below;
    }
    if (late_share || below || short_of_margin) {
        if (late_share) {
            late_percent_ = recent_late * 100 / recent;
        }
        if (!frame.threaded && multiplier_ > 1 && recent_started_late * 2 >= recent_late) {
            // Inline cycles that start late hold the game's frame thread for
            // the generated slots, so a higher multiplier only slows it more.
            multiplier_ = 1;
            probing_ = false;
            inline_hold_until_ = now + kInlineHold;
            gave_up_inline = true;
        } else if (held && multiplier_ == 1) {
            // Stay at full rate until the hold ends.
        } else if (probing_) {
            // The lower multiplier could not keep up: go back and wait longer
            // before probing again.
            multiplier_ = std::min(probe_from_, frame.memory_ceiling);
            probing_ = false;
            probe_failed = true;
            probe_backoff_ = std::min(probe_backoff_ * 2, policy_.initial_backoff * (1 << kAutoMaxBackoffDoublings));
        } else if (!frame.memory_pressure && multiplier_ < frame.memory_ceiling) {
            ++multiplier_;
        } else if (multiplier_ > 1) {
            // Nothing higher to step to, and no probe down from a game that
            // stays late. A game late here as long as a probe backs off,
            // though its own time per frame is within reach of a step down,
            // is held back by the multiplier, not by its own work: probe that
            // step (velocity7 in Star Citizen on Virtual Desktop at 144 Hz,
            // 2026-10-14: 22-24 fps at 4x for 16 s with about 16 ms of its own
            // work a frame, where it had held 48 at 3x). A probe that cannot
            // keep up goes back and doubles the wait, as any probe. Only where
            // the game's own time is measured: inline, its waits say nothing
            // of it.
            late_at_ceiling = true;
            if (!late_at_ceiling_since_ || *late_at_ceiling_since_ < changed_at_) {
                late_at_ceiling_since_ = now;
            } else if (now - *late_at_ceiling_since_ >= probe_backoff_ && frame.threaded && multiplier_ > lowest &&
                       frame.own_ms.size() >= 8 && ProbeInReach(frame, multiplier_ - 1, frame.game_grid)) {
                const FrameGenAutoLoad load = load_of();
                if (!(rules_.reach && multiplier_ == 2 && FullRateVeto(load, now, nullptr))) {
                    left_ceiling_after = now - *late_at_ceiling_since_;
                    probe_from_ = multiplier_;
                    --multiplier_;
                    probing_ = true;
                    probe_load_ = load;
                    probe_early_ = false;
                }
            }
        }
        probe_not_before_ = now + probe_backoff_;
    } else if (probing_ && judged && now - changed_at_ >= policy_.probe_confirm) {
        // Not before it was judged: a probe still too short of frames to
        // fail is not confirmed.
        probing_ = false;
        probe_backoff_ = policy_.initial_backoff;
        probe_not_before_ = now + probe_backoff_;
        // What failed before says nothing against a step that holds now.
        early_blocked_ = false;
        if (multiplier_ == 1) {
            full_rate_failures_.clear();
            full_rate_failed_ = 0;
            full_rate_unmeasured_.reset();
        }
        const double rate = frame.app_frames ? RatePerSecond(*frame.app_frames, now) : 0.0;
        log.push_back("Frame Generation automatic multiplier stays at " +
                      (multiplier_ == 1 ? std::string("full rate") : MultiplierText(multiplier_)) +
                      ": the probe held for " +
                      Number(std::chrono::duration<double>(now - changed_at_).count(), 0) + " s" +
                      (rate > 0.0 ? ", the game at " + Number(rate, 1) + " fps." : "."));
    } else if (!probing_ && multiplier_ > lowest && (now >= probe_not_before_ || rules_.reach) && !cadence_.empty() &&
               now - cadence_.front().time >= policy_.steady && steady >= 8 && steady_late * 50 <= steady &&
               ProbeInReach(frame, multiplier_ - 1, frame.game_grid)) {
        // Five steady seconds with at most 2% of frames late, and a game
        // whose own time per frame is within reach of one step down: try it.
        // Within reach on the grid the step's frames are timed by: where the
        // runtime holds frames to twice its refresh period and reports that,
        // a 2x frame has two such periods, and judged on the refresh period
        // Auto would stay a step higher.
        const FrameGenAutoLoad load = load_of();
        const bool due = now >= probe_not_before_;
        // From 3x or more, before the back-off has run out: the step up may
        // have been for a hitch, or behind a back-off that failed probes at
        // full rate had doubled, while the game's work is far inside the
        // lower step (Star Citizen, 2026-11-21, 07:53:41: 80 s at 24 fps
        // with 12 ms of own time and 15 ms pending a frame, where 2x allows
        // 27.8). Both measures present, the larger well inside the step, and
        // the two together (the frame time if nothing of them overlapped)
        // within a probe's reach. Wrong, it fails as any probe and no other
        // comes early until one holds.
        const double lower_ms = static_cast<double>(multiplier_ - 1) * static_cast<double>(frame.game_grid) / 1e6;
        probe_early = !due && rules_.reach && multiplier_ >= 3 && !early_blocked_ && frame.threaded && load.busy &&
                      load.pending && lower_ms > 0.0 &&
                      std::max(load.own_ms, load.pending_ms) <= rules_.early_inside * lower_ms &&
                      (load.own_ms + load.pending_ms) * reach_share <= lower_ms;
        std::string veto;
        if (!due && !probe_early) {
            // Not yet.
        } else if (rules_.reach && multiplier_ == 2 && FullRateVeto(load, now, &veto)) {
            if (!veto_logged_) {
                veto_logged_ = true;
                log.push_back("Frame Generation automatic multiplier stays at 2x: " + veto);
            }
        } else {
            probe_from_ = multiplier_;
            --multiplier_;
            probing_ = true;
            probe_load_ = load;
            probe_early_ = probe_early;
        }
    }
    if (!late_at_ceiling) {
        late_at_ceiling_since_.reset();
    }
    if (multiplier_ != before) {
        changed_at_ = now;
        if (probing_) {
            probe_started_at_ = now;
        }
        ClearCadence();
        below_since_.reset();
        veto_logged_ = false;
        const bool stepped_up = multiplier_ > before && !gave_up_inline;
        // Why it stepped up: for a hitch or a mode switch where one ended
        // within the second judged (FrameGenAutoRules::transient_window),
        // for sustained lateness otherwise. No hitch decides a whole probe's
        // average.
        Cause cause = Cause::kSustained;
        std::string cause_text = "sustained";
        if (stepped_up && (late_share || !short_of_margin) && disturbed_at_ != TimePoint{} &&
            now - disturbed_at_ <= rules_.transient_window) {
            cause = disturbance_;
            cause_text = std::string(cause == Cause::kTransient ? "transient, " : "mode switch, ") +
                         disturbance_text_ + " " +
                         Number(std::chrono::duration<double>(now - disturbed_at_).count(), 1) + " s earlier";
        }
        if (stepped_up && probe_failed && probe_early_ && cause == Cause::kSustained) {
            early_blocked_ = true;
        }
        // A step up for a hitch or a mode switch is most likely not needed
        // once it is over: checked again after a few seconds (the probe
        // still wants its steady stretch first), not after a back-off that
        // failed probes had doubled, and a probe that failed for one does not
        // double it (Star Citizen, 2026-11-21: 80 s at 24 fps after 0.5 s
        // hitches at 07:53:41, with 12 ms of own time a frame). A game that
        // hitches again and again gets this once per transient_spacing: the
        // next such step backs off as sustained lateness does, so it does
        // not go up and down every few seconds.
        if (stepped_up && rules_.cause_backoff && cause != Cause::kSustained) {
            if (transient_step_at_ == TimePoint{} || now - transient_step_at_ >= rules_.transient_spacing) {
                recheck = true;
                probe_backoff_ = backoff_before;
                probe_not_before_ = now + rules_.transient_recheck;
                // From the step that got the early check, not from every
                // one: a game hitching every 25 s got it once and never again.
                transient_step_at_ = now;
            } else {
                cause_text += " (the second within " +
                              Number(std::chrono::duration<double>(rules_.transient_spacing).count(), 0) + " s)";
            }
        }
        if (stepped_up && before == 1 && cause == Cause::kSustained && rules_.reach) {
            // Full rate did not hold, engaged for or probed: at the load the
            // probe started from, or the one measured once the game is held.
            if (probe_failed && probe_load_.busy) {
                NoteFullRateFailure(probe_load_, now);
            } else {
                full_rate_unmeasured_ = now;
            }
        }
        if (gave_up_inline) {
            log.push_back("Frame Generation automatic multiplier " + MultiplierText(before) +
                          " -> full rate: generated cycles kept starting late (" + std::to_string(late_percent_) +
                          "% of frames late), so the game's frame takes longer than the runtime allows before the "
                          "first generated slot and Frame Generation would only slow it. Retrying in " +
                          std::to_string(kInlineHold.count()) + " s. Extrapolate on Direct3D 12 presents from its "
                          "own thread and avoids this.");
        } else {
            const bool up = multiplier_ > before;
            log.push_back(
                "Frame Generation automatic multiplier " +
                (before == 1 ? std::string("full rate") : MultiplierText(before)) + " -> " +
                (multiplier_ == 1 ? std::string("full rate") : MultiplierText(multiplier_)) +
                (up ? " (" + std::string(probe_failed ? "the probe failed: " : "") +
                          (late_share ? std::to_string(late_percent_) + "% of frames late" +
                                            (fill ? ", the game at " + Number(engaged_rate, 1) + " fps" : std::string())
                                      : below_text) +
                          "; cause: " + cause_text +
                          (recheck ? ", checked again in " +
                                         Number(std::chrono::duration<double>(rules_.transient_recheck).count(),
                                                rules_.transient_recheck.count() % 1000 ? 1 : 0) +
                                         " s"
                           : probe_backoff_ > policy_.initial_backoff
                               ? ", next probe in " + std::to_string(probe_backoff_.count() / 1000) + " s"
                               : std::string()) +
                          ")."
                    : left_ceiling_after.count() > 0.0
                        ? " (probing a lower multiplier: " + std::to_string(late_percent_) + "% of frames late for " +
                              Number(left_ceiling_after.count(), 1) +
                              " s with no higher one to step to, though the game's own time per frame is within "
                              "reach of this one)."
                    : probe_early_
                        ? " (probing a lower multiplier early: " + probe_load_.Text() + ", well inside the " +
                              Number(static_cast<double>(multiplier_) * static_cast<double>(frame.game_grid) / 1e6,
                                     1) +
                              " ms a frame has there)."
                    : probe_load_.busy ? " (probing a lower multiplier: " + probe_load_.Text() + ")."
                                       : " (probing a lower multiplier)."));
        }
    }
    return decision;
}

bool FrameGenAutoController::ProbeInReach(const Frame& frame, std::uint32_t slots, std::int64_t period) const {
    // Inline, the game's frame thread is held for the generated slots, so its
    // waits say nothing of its own time; until measured, probes go as before.
    if (!frame.threaded || frame.own_ms.size() < 8 || period <= 0) {
        return true;
    }
    // A probe a game cannot keep up with costs seconds of late frames (each
    // about 2 s at 37-87% late in DCS on Varjo, 2026-10-14: 17-22 ms a frame
    // at 2x, against 11.1 ms refreshes). Within reach as Dynamic judges its
    // probes: the game's own rate at least that share of the step's.
    const double reach = dynamic_.stay_above - kProbeReach;
    return Median(frame.own_ms) * reach <= static_cast<double>(slots) * static_cast<double>(period) / 1e6;
}

void FrameGenAutoController::NoteFullRateFailure(const FrameGenAutoLoad& load, TimePoint now) {
    if (!load.busy) {
        return;
    }
    ++full_rate_failed_;
    full_rate_failures_.push_back({load, now});
    if (full_rate_failures_.size() > 4) {
        full_rate_failures_.erase(full_rate_failures_.begin());
    }
    veto_logged_ = false;
}

bool FrameGenAutoController::FullRateVeto(const FrameGenAutoLoad& load, TimePoint now, std::string* text) {
    // The memory doubles with each failure since full rate last held: a
    // game that keeps failing it is asked less often.
    const std::uint32_t doublings = full_rate_failed_ > 1 ? std::min(full_rate_failed_ - 1, 8u) : 0u;
    const std::chrono::milliseconds memory = std::min(rules_.reach_memory * (1 << doublings), rules_.reach_memory_max);
    full_rate_failures_.erase(std::remove_if(full_rate_failures_.begin(), full_rate_failures_.end(),
                                             [&](const Failure& failure) { return now - failure.at >= memory; }),
                              full_rate_failures_.end());
    if (!load.busy) {
        return false; // not measured: the probe tells
    }
    for (const Failure& failure : full_rate_failures_) {
        // No lighter in any measure both have: what could not hold full rate
        // then cannot now. Lighter by the share, and by more than the
        // measures' own noise (a pending time of hundredths of a millisecond
        // halves and doubles from one second to the next).
        // Lighter: one measure down by that, and the other (where both have
        // it) not up by as much. One down while the other rose is the load
        // moving between the game's threads and its GPU, not coming down.
        const auto margin = [&](double then_ms) {
            return std::max((1.0 - rules_.reach_drop) * then_ms, kAutoLoadNoiseMs);
        };
        const double own_down = failure.load.own_ms - load.own_ms;
        bool lighter = own_down > margin(failure.load.own_ms);
        if (load.pending && failure.load.pending) {
            const double pending_down = failure.load.pending_ms - load.pending_ms;
            const bool own_up = -own_down > margin(failure.load.own_ms);
            const bool pending_up = -pending_down > margin(failure.load.pending_ms);
            lighter = (lighter && !pending_up) || (pending_down > margin(failure.load.pending_ms) && !own_up);
        }
        if (lighter) {
            continue;
        }
        if (text) {
            *text = "full rate did not hold " + Number(std::chrono::duration<double>(now - failure.at).count(), 0) +
                    " s ago at " + failure.load.Text() + ", and it is " + load.Text() +
                    " now. No probe to full rate until either is below " + Number(rules_.reach_drop * 100.0, 0) +
                    "% of that (and 0.5 ms less) with the other no higher, or for another " +
                    Number(std::chrono::duration<double>(memory - (now - failure.at)).count(), 0) + " s.";
        }
        return true;
    }
    return false;
}

} // namespace depthxr
