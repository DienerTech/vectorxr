#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace depthxr {

// Dynamic multiplier policy (tests shorten the times).
struct FrameGenDynamicPolicy {
    double engage_below{0.90};                    // standing by: engage once the game runs below this share of the refresh rate...
    std::chrono::milliseconds engage_after{2000}; // ...this long without a break
    double stay_above{0.95};                      // a probe stays standing by only if the game holds this share
    std::chrono::milliseconds settle{2000};       // after any switch, nothing is judged (allocation, first write)
    std::chrono::milliseconds guard_window{2500}; // engaged: the benefit guard's window
    std::chrono::milliseconds hold{10000};        // after a stand-down: no engagement for this long, doubling...
    std::chrono::milliseconds hold_max{160000};   // ...up to this
    std::chrono::milliseconds probe_after{30000}; // engaged without a guard trigger this long: probe standing by, doubling...
    std::chrono::milliseconds probe_max{240000};  // ...up to this after each failed probe
    // Benefit guard: each stands down after two failing windows in a row.
    double distinct_margin_fps{2.0}; // (a) distinct frames per second over the game's own rate before engaging
    double generated_share{0.2};     // (b) generated frames per second over the refreshes the game misses
    double unready_share{0.05};      // (c) refreshes whose real frame was not on the GPU yet, at most
    double late_analyses_share{0.5}; // (d) analyses ending after their frames were needed, at most
    double game_rate_share{0.75};    // (e) the game's own rate engaged, at least this share of its rate before
};

// Auto's rules beyond its late share (0.22; a user's Star Citizen and
// Starfield sessions on Frame rate "Auto", 2026-11-21). Each is a research
// switch read at Start, on unless its switch says 0, so a flight can turn
// one off to compare (FrameGenPresenter::Start names them); with all of them
// off Auto judges as it did before them. Tests set them and shorten the
// times.
struct FrameGenAutoRules {
    // VECTORXR_FRAMEGEN_AUTO_CADENCE_FILTER: frames that say nothing about
    // the game's load stay out of Auto's cadence (no projection layer, late
    // around a swapchain being made or destroyed, the first after a pause).
    bool cadence_filter{true};
    // A late frame this soon after the game made or destroyed a swapchain
    // carries that cost. Two seconds: Star Citizen makes its theater mode's
    // two swapchains two seconds apart, and its VR mode's six over three.
    std::chrono::milliseconds swapchain_settle{2000};
    // ...and only while the game has been making or destroying them for no
    // longer than this without a break of swapchain_settle: one that does so
    // every second or two (an overlay's quad, a resize) would otherwise have
    // its late frames left out for as long as it does.
    std::chrono::milliseconds swapchain_churn_max{8000};
    // VECTORXR_FRAMEGEN_AUTO_ENGAGE_BELOW: at full rate Auto also engages
    // once the game runs below Dynamic's share of the refresh rate for
    // Dynamic's time (FrameGenDynamicPolicy::engage_below, engage_after), not
    // only once its frames take over 1.25 refreshes; a probe at full rate
    // holds only above Dynamic's stay_above.
    bool engage_below{true};
    // VECTORXR_FRAMEGEN_AUTO_REACH: the game's measured work per frame (its
    // own time, and how long its GPU work was still pending when a frame
    // ended: FrameGenAutoLoad) decides two things. Full rate is not probed
    // while neither measure has come down since full rate last failed; and
    // from 3x or more a probe comes without waiting out the back-off once
    // both are well inside the lower step.
    bool reach{true};
    // Full rate that failed is not probed again while both measures stay at
    // or above this share of what they were then...
    double reach_drop{0.90};
    // ...for at most this long, doubling with each further failure up to
    // reach_memory_max: then a probe tells again.
    std::chrono::milliseconds reach_memory{300000};
    std::chrono::milliseconds reach_memory_max{1200000};
    // Full rate that failed as Auto engaged is remembered at the load
    // measured once the game is held: with both measures, or after this long
    // with the game's own time alone (a backend that reports no capture
    // times).
    std::chrono::milliseconds reach_measure_wait{3000};
    // The early probe: the larger measure within this share of the lower
    // step's frame time (and the two together within a probe's reach).
    double early_inside{0.65};
    // A step up's cause, for its log line and its back-off: transient or a
    // mode switch when a hitch (a pause, or a frame of over long_frame times
    // its expected time), a frame late around a swapchain change, or a frame
    // without a projection layer ended within transient_window before it;
    // sustained otherwise.
    std::chrono::milliseconds transient_window{1000};
    double long_frame{4.0};
    // VECTORXR_FRAMEGEN_AUTO_CAUSE_BACKOFF: a step up put down to a hitch
    // or a mode switch is checked again after transient_recheck instead of
    // the back-off (which a failed probe does not double then); another such
    // step within transient_spacing of the last backs off as sustained
    // lateness does.
    bool cause_backoff{true};
    std::chrono::milliseconds transient_recheck{3000};
    std::chrono::milliseconds transient_spacing{30000};
    // VECTORXR_FRAMEGEN_AUTO_FILL_HOLD: where every refresh gets an image of
    // its own time whatever the gap between real frames (Frame::fills_gaps),
    // late frames alone do not step up; the game's rate has to fall below
    // what the multiplier stands for, 1 / (multiplier * kLateFactor) of the
    // refresh rate (36 fps at 2x on 90 Hz). Star Citizen, 2026-12-21: 23 of
    // 29 steps from 2x to 3x came with the game at 36 to 39 fps and every
    // refresh already showing a new image, and each held it to 30.
    bool fill_hold{true};
    // A probe is kept only if the game averaged this much above that rate
    // over the whole of it, so a game hovering at it stays at the higher
    // multiplier instead of going up and down. On the average, not at any
    // moment: Star Citizen, 2026-12-21, ran 13 s of a probe at 42.5 fps, and
    // one dip to 37.6 ended it for 40 s at 30 fps.
    double fill_margin{1.05};
    // The rate is taken over a second: below it for this long besides, so
    // that one hitch, gone from that second by then, steps nothing up and
    // ends no probe.
    std::chrono::milliseconds fill_below{1000};
};

// Auto, presenting from its own thread: the game's work per frame as
// measured while it is held at the multiplier (medians; a measure is absent
// until enough samples of it exist). What the two measures say, and how far
// Auto uses them, is set out at FrameGenAutoLoad::Of.
struct FrameGenAutoLoad {
    bool busy{false};       // own_ms is measured
    bool pending{false};    // pending_ms is measured
    double own_ms{0.0};     // from one wait to the next, the cadence's holds left out
    double pending_ms{0.0}; // from a frame's end to its views' capture having run on the GPU

    // From the last samples of each (up to 32, any order): own_ms once
    // `samples` of it exist (at least one), pending_ms once own_ms is and 8
    // of it exist. Nothing where the game's frames are not presented from
    // the presenter thread (`threaded`): inline, its waits say nothing of it.
    static FrameGenAutoLoad Of(bool threaded, std::span<const double> own_ms, std::span<const double> pending_ms,
                               std::size_t samples = 8);
    // For the log.
    std::string Text() const;
};

namespace framegen_auto {
// The highest multiplier.
inline constexpr std::uint32_t kMaxMultiplier = 4;
// A frame is late once it takes this much longer than its refreshes.
inline constexpr double kLateFactor = 1.25;
// Probes (Auto's, and Dynamic's standing by) only for a game whose rate is
// within this share of the refresh rate of FrameGenDynamicPolicy::stay_above.
inline constexpr double kProbeReach = 0.10;
// Why Auto and Dynamic go back to full rate while the runtime halves.
inline constexpr const char* kHalvingStandDown = "the runtime holds frames to half rate";

// Frames per second over the stamps of the last second (0 for fewer than
// two); older stamps are dropped from `stamps`.
double RatePerSecond(std::deque<std::chrono::steady_clock::time_point>& stamps,
                     std::chrono::steady_clock::time_point now);
// As RatePerSecond, counting only the stamps after `since` (frames up to a
// switch, the one whose end made it included, say nothing about the frames
// after it, nor does the gap the switch itself takes).
double RateSince(std::deque<std::chrono::steady_clock::time_point>& stamps, std::chrono::steady_clock::time_point now,
                 std::chrono::steady_clock::time_point since);
} // namespace framegen_auto

// Frame Generation's automatic multiplier ("Auto", and Dynamic where the
// presenter thread cannot run it): steps up while the game misses its
// cadence (or, at full rate, runs below a share of the refresh rate), probes
// one step down after a steady stretch, backing off when a probe fails.
//
// It decides from what it is handed alone: each call says when it happened
// (the presenter's steady clock, read once per game frame), and nothing here
// reads a clock or waits, so the same frames at the same times always give
// the same decisions. FrameGenPresenter owns one and calls it under its
// mutex; tests drive one with exact timestamps
// (layer/tests/framegen_auto_tests.cpp).
class FrameGenAutoController {
public:
    using Clock = std::chrono::steady_clock;
    using TimePoint = Clock::time_point;

    // The timings (FrameGenPresenter::SetAutoPolicy) and the rules.
    struct Policy {
        std::chrono::milliseconds settle{2000};          // after a change nothing is judged
        std::chrono::milliseconds steady{5000};          // steady this long: probe one step down
        std::chrono::milliseconds probe_confirm{15000};  // a probe that holds this long is kept
        std::chrono::milliseconds initial_backoff{10000}; // between probes, doubling after each failure
    };

    // A game frame ended, Auto in charge (FrameGenPresenter::UpdateAutoLocked
    // got past what Auto judges nothing in: not Auto, no period, not
    // runnable, the runtime's clock displaced, Dynamic in charge).
    struct Frame {
        TimePoint now{};
        // The frame as presented: engaged (held to `multiplier` refreshes),
        // and whether its period only echoed the game's own interval.
        bool engaged{false};
        std::uint32_t multiplier{1};
        bool period_echoed{false};
        // Inline: the engaged cycle's first slot was already past due.
        bool started_late{false};
        // It ended with a projection layer.
        bool renderable{true};
        // The period it was presented on (its own, or the last one known),
        // and the runtime's refresh period (0 unknown), nanoseconds.
        std::int64_t period{0};
        std::int64_t refresh_period{0};
        // The grid the game's frames are timed by (FrameGenPresenter::
        // GameGridLocked) and the gap that is a pause, not the game's pace
        // (PauseLimitLocked), nanoseconds.
        std::int64_t game_grid{0};
        std::int64_t pause_limit{0};
        // Presenting from the presenter thread (the game's own time measured).
        bool threaded{false};
        // Just in time: each refresh between two real frames is generated for
        // its own time, however many there are, so a game frame that takes
        // longer than the multiplier's refreshes repeats nothing.
        bool fills_gaps{false};
        // Process video memory near its budget, and the multiplier Auto may
        // use at most until it frees up (the presenter keeps both).
        bool memory_pressure{false};
        std::uint32_t memory_ceiling{framegen_auto::kMaxMultiplier};
        // The runtime holds frames to half its refresh rate, last shown then.
        bool runtime_halving{false};
        std::optional<TimePoint> halving_confirmed_at;
        // The profile's lowest rate for Auto (autoLowestRate: 2 to 4), 0 or 1
        // for none (and for Dynamic run as Auto).
        std::uint32_t lowest_setting{0};
        // The game's frame ends, this one's last (the presenter's; stamps
        // older than a second are dropped here, as its other readers do).
        std::deque<TimePoint>* app_frames{nullptr};
        // The game's work per frame: its last own times and GPU pending
        // times, ms (FrameGenAutoLoad::Of).
        std::span<const double> own_ms;
        std::span<const double> pending_ms;
    };

    // What a frame changed beyond the multiplier and probe (Multiplier(),
    // Probing()): lines for the log, in order, and the frames left out.
    struct Decision {
        std::vector<std::string> log;
        // The one line is a step down for video memory: the budget follows it.
        bool log_memory_budget{false};
        bool left_no_projection{false};
        bool left_pause{false};
        bool left_swapchain{false};
    };

    void SetPolicy(const Policy& policy);
    const Policy& GetPolicy() const { return policy_; }
    void SetRules(const FrameGenAutoRules& rules) { rules_ = rules; }
    const FrameGenAutoRules& Rules() const { return rules_; }
    // Its rate thresholds and holds (FrameGenPresenter::SetDynamicPolicy).
    void SetDynamicPolicy(const FrameGenDynamicPolicy& policy);

    Decision OnFrame(const Frame& frame);
    // A game frame ended that Auto judges nothing in: its cadence starts
    // afresh from it. `idle`: not Auto, or not runnable (the rate rule's
    // stretch below the threshold starts over too); not idle: Dynamic.
    void OnFrameUnjudged(TimePoint now, bool idle);
    // Something stalled the game's frames, or held them to another rate (a
    // switch of multiplier or mode, new output images, the runtime's clock
    // recovering, Dynamic engaging or standing down): what follows settles
    // again and its cadence starts afresh.
    void OnChange(TimePoint now);
    // The game made or destroyed a swapchain.
    void OnSwapchainChange(TimePoint at);
    // Frame Generation turned off and on: full rate, the first back-off, no
    // probe pending, no hold (the cadence follows with OnChange).
    void Reenable();
    // A new session: as constructed, the policy and rules kept.
    void ResetSession();

    std::uint32_t Multiplier() const { return multiplier_; }
    bool Probing() const { return probing_; }
    TimePoint ChangedAt() const { return changed_at_; }
    const std::optional<TimePoint>& LastAppEnd() const { return last_app_end_; }
    const std::optional<TimePoint>& InlineHoldUntil() const { return inline_hold_until_; }
    const std::optional<TimePoint>& HalvingHoldUntil() const { return halving_hold_until_; }
    std::chrono::milliseconds ProbeBackoff() const { return probe_backoff_; }

private:
    friend class FrameGenFlowTestPeer; // holds a probe under way (framegen_presenter_tests)

    enum class Cause { kSustained, kTransient, kModeSwitch };
    struct Cadence {
        TimePoint time;
        bool late{false};
        bool started_late{false}; // inline: the cycle's first slot was already past due
    };
    struct Failure {
        FrameGenAutoLoad load;
        TimePoint at{};
    };

    // The cadence starts afresh, and with it the second below the
    // multiplier's rate and the average judged on it (fill_hold).
    void ClearCadence() {
        cadence_.clear();
        fill_below_since_.reset();
        judged_frames_ = 0;
        judged_time_ = {};
    }
    // Whether the game's own time per frame is within reach of `slots`
    // periods a frame (`period`: the grid its frames are timed by).
    bool ProbeInReach(const Frame& frame, std::uint32_t slots, std::int64_t period) const;
    // Full rate did not hold at `load` (FrameGenAutoRules::reach).
    void NoteFullRateFailure(const FrameGenAutoLoad& load, TimePoint now);
    // Whether full rate is not to be probed at `load`: it failed at a load
    // no heavier in either measure, within the memory. `text`: for the log.
    bool FullRateVeto(const FrameGenAutoLoad& load, TimePoint now, std::string* text);

    Policy policy_;
    FrameGenAutoRules rules_;
    FrameGenDynamicPolicy dynamic_;

    std::uint32_t multiplier_{1}; // 1 = full rate, no generation; Auto starts there
    std::deque<Cadence> cadence_;
    std::optional<TimePoint> last_app_end_;
    TimePoint changed_at_{};
    TimePoint probe_not_before_{};
    std::chrono::milliseconds probe_backoff_{10000};
    bool probing_{false};
    TimePoint probe_started_at_{}; // the probe's own switch
    std::uint32_t probe_from_{0};
    // Since when every judgement found the game late with no higher
    // multiplier to step to; before the last change, none.
    std::optional<TimePoint> late_at_ceiling_since_;
    std::size_t late_percent_{0}; // for the log
    // At full rate (engage_below): since when the game has run below the
    // share of the refresh rate it engages under, without a break.
    std::optional<TimePoint> below_since_;
    // Engaged (fill_hold): since when the game has run below the rate its
    // multiplier stands for, without a break.
    std::optional<TimePoint> fill_below_since_;
    // The frames the cadence took in since it last started afresh, and the
    // time they took: a probe's average rate (fill_margin). cadence_ itself
    // goes back a few seconds only.
    std::uint64_t judged_frames_{0};
    Clock::duration judged_time_{};
    // What last disturbed the game's frames (FrameGenAutoRules::
    // transient_window): when, what, and for a hitch its length.
    TimePoint disturbed_at_{};
    Cause disturbance_{Cause::kSustained};
    std::string disturbance_text_;
    // When Auto last stepped up for a hitch or a mode switch (cause_backoff).
    TimePoint transient_step_at_{};
    // The loads full rate failed at (a few, the newest last), how many
    // failures since a probe at full rate last held, and a failure whose
    // load is still to be measured (a step up from full rate: measured once
    // the game is held at the multiplier).
    std::vector<Failure> full_rate_failures_;
    std::uint32_t full_rate_failed_{0};
    std::optional<TimePoint> full_rate_unmeasured_;
    bool veto_logged_{false}; // this stretch of refused probes is in the log
    // The probe under way: the load it started from, and whether it came
    // early; an early probe that failed, none again until a probe holds.
    FrameGenAutoLoad probe_load_;
    bool probe_early_{false};
    bool early_blocked_{false};
    // The last frame had no projection layer (cadence_filter): the next one
    // with one starts the cadence afresh.
    bool no_projection_{false};
    // When the game last made or destroyed a swapchain, and since when it
    // has done so without a break of FrameGenAutoRules::swapchain_settle
    // (swapchain_churn_max).
    TimePoint swapchain_changed_at_{};
    TimePoint swapchain_churn_since_{};
    // Full rate until then: inline cycles kept starting late...
    std::optional<TimePoint> inline_hold_until_;
    // ...or, while the runtime still halves, it was shown while engaged (the
    // hold doubling from FrameGenDynamicPolicy::hold up to its hold_max).
    std::optional<TimePoint> halving_hold_until_;
    std::chrono::milliseconds halving_hold_{10000};
};

} // namespace depthxr
