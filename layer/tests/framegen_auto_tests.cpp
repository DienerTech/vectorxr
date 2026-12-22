// Frame Generation Auto's rules (FrameGenAutoController), on synthetic time:
// every game frame is handed to the controller with an exact timestamp, so
// each test runs in milliseconds and gives the same result on any machine
// under any load. The wall-clock presenter tests (framegen_presenter_tests
// --group auto) keep a few end-to-end runs of the same rules through the
// presenter; the margins those needed on hosted CI runners are not needed
// here, and the edge cases that broke them are tested exactly.
//
// Unless a test says otherwise Auto runs with the shipped timings (2 s
// settle, 5 s steady, 15 s probe confirmation, 10 s first back-off) and rules,
// against a 90 Hz runtime.

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <functional>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>
#include <tuple>
#include <vector>

#include "depthxr/framegen_auto.h"

using namespace std::chrono_literals;

namespace depthxr {
namespace {

using Clock = std::chrono::steady_clock;
using TimePoint = Clock::time_point;
using Ns = std::chrono::nanoseconds;

constexpr std::int64_t kRefreshNs = 11'111'111; // 90 Hz
constexpr Ns kRefresh{kRefreshNs};

int g_failures = 0;
int g_checks = 0;
std::string g_test;

void Check(bool condition, const std::string& what) {
    ++g_checks;
    if (!condition) {
        ++g_failures;
        std::cerr << "FAILED: " << g_test << ": " << what << std::endl;
    }
}

Ns Refreshes(double count) {
    return Ns(static_cast<std::int64_t>(count * static_cast<double>(kRefreshNs)));
}

Ns PerSecond(double fps) {
    return Ns(static_cast<std::int64_t>(1e9 / fps));
}

// One Auto, the game's frames handed to it as the presenter does.
struct Sim {
    FrameGenAutoController controller;
    std::deque<TimePoint> app_frames;
    const TimePoint start = TimePoint{} + std::chrono::hours(1);
    TimePoint now = start;
    std::vector<std::string> log;
    struct Change {
        double at; // seconds since start
        std::uint32_t from;
        std::uint32_t to;
    };
    std::vector<Change> changes;
    std::uint32_t highest = 1;
    std::uint64_t frames = 0;
    std::uint64_t left_no_projection = 0, left_pause = 0, left_swapchain = 0;

    // What the presenter hands it besides the frame's time.
    bool renderable = true;
    bool started_late = false;
    bool threaded_when_engaged = true; // the presenter thread runs while engaged
    bool fills_gaps = true;            // just in time, as every backend with a presenter thread runs
    bool memory_pressure = false;
    std::uint32_t memory_ceiling = framegen_auto::kMaxMultiplier;
    bool runtime_halving = false;
    std::optional<TimePoint> halving_confirmed_at;
    std::uint32_t lowest = 0;
    std::int64_t period = kRefreshNs;
    std::int64_t game_grid = kRefreshNs;
    std::int64_t pause_limit = 250'000'000;
    // The game's work while engaged, as the presenter measures it.
    std::vector<double> own_ms;
    std::vector<double> pending_ms;

    explicit Sim(const FrameGenAutoRules& rules = {}, const FrameGenAutoController::Policy& policy = {},
                 const FrameGenDynamicPolicy& dynamic = {}) {
        controller.SetPolicy(policy);
        controller.SetRules(rules);
        controller.SetDynamicPolicy(dynamic);
    }

    // FG_AUTO_TRACE=1: every decision, to compare runs.
    ~Sim() {
        if (std::getenv("FG_AUTO_TRACE")) {
            std::cout << g_test << ": " << frames << " frames, " << Trace() << "\n";
        }
    }

    double Seconds() const { return std::chrono::duration<double>(now - start).count(); }
    std::uint32_t Multiplier() const { return controller.Multiplier(); }

    // A game frame ended `took` after the last one.
    void Frame(Ns took) {
        now += took;
        ++frames;
        app_frames.push_back(now);
        const std::uint32_t multiplier = controller.Multiplier();
        FrameGenAutoController::Frame frame;
        frame.now = now;
        frame.engaged = multiplier >= 2;
        frame.multiplier = multiplier;
        frame.started_late = started_late;
        frame.renderable = renderable;
        frame.period = period;
        frame.refresh_period = kRefreshNs;
        frame.game_grid = game_grid;
        frame.pause_limit = pause_limit;
        frame.threaded = multiplier >= 2 && threaded_when_engaged;
        frame.fills_gaps = frame.threaded && fills_gaps;
        frame.memory_pressure = memory_pressure;
        frame.memory_ceiling = memory_ceiling;
        frame.runtime_halving = runtime_halving;
        frame.halving_confirmed_at = halving_confirmed_at;
        frame.lowest_setting = lowest;
        frame.app_frames = &app_frames;
        frame.own_ms = own_ms;
        frame.pending_ms = pending_ms;
        const FrameGenAutoController::Decision decision = controller.OnFrame(frame);
        log.insert(log.end(), decision.log.begin(), decision.log.end());
        left_no_projection += decision.left_no_projection ? 1 : 0;
        left_pause += decision.left_pause ? 1 : 0;
        left_swapchain += decision.left_swapchain ? 1 : 0;
        if (controller.Multiplier() != multiplier) {
            changes.push_back({Seconds(), multiplier, controller.Multiplier()});
            highest = std::max(highest, controller.Multiplier());
        }
    }

    // Frames for `seconds`, each taking game(multiplier, index) after the
    // last; `each` after every frame, true to stop early.
    using Game = std::function<Ns(std::uint32_t multiplier, std::uint64_t index)>;
    void Run(double seconds, const Game& game, const std::function<bool()>& each = {}) {
        const TimePoint until = now + Ns(static_cast<std::int64_t>(seconds * 1e9));
        std::uint64_t index = 0;
        while (now < until) {
            Frame(game(controller.Multiplier(), index++));
            if (each && each()) break;
        }
    }

    // A change (a switch, new output images): what follows settles again.
    void Changed() { controller.OnChange(now); }
    void Swapchain() { controller.OnSwapchainChange(now); }

    std::vector<std::string> Lines(const std::string& part) const {
        std::vector<std::string> lines;
        for (const std::string& line : log) {
            if (line.find(part) != std::string::npos) lines.push_back(line);
        }
        return lines;
    }
    std::string Said() const {
        std::string text;
        for (const std::string& line : log) text += "\n    " + line;
        return text;
    }
    std::string Trace() const {
        std::ostringstream text;
        for (const Change& change : changes) text << change.at << "s:" << change.from << "->" << change.to << " ";
        return text.str() + Said();
    }
    // When it first reached `multiplier` (seconds since start), -1 never.
    double FirstAt(std::uint32_t multiplier) const {
        for (const Change& change : changes) {
            if (change.to == multiplier) return change.at;
        }
        return -1.0;
    }
    std::size_t Probes() const {
        return static_cast<std::size_t>(std::count_if(changes.begin(), changes.end(), [](const Change& change) {
            return change.to < change.from;
        }));
    }
};

// At full rate each frame takes ticks[i % size] refreshes (a paced runtime);
// engaged, the game has room to spare and takes the multiplier's refreshes.
Sim::Game TicksAtFullRate(std::vector<double> ticks) {
    return [ticks](std::uint32_t multiplier, std::uint64_t index) {
        return multiplier >= 2 ? Refreshes(multiplier) : Refreshes(ticks[index % ticks.size()]);
    };
}

// Each frame takes `interval` whatever the multiplier.
Sim::Game Every(Ns interval) {
    return [interval](std::uint32_t, std::uint64_t) { return interval; };
}

// A game with `work` of its own a frame against a paced runtime: whole
// refreshes, at least the multiplier's.
Sim::Game Work(double refreshes) {
    return [refreshes](std::uint32_t multiplier, std::uint64_t) {
        return Refreshes(std::max<double>(multiplier, std::ceil(refreshes - 1e-9)));
    };
}

FrameGenAutoRules RulesOff() {
    FrameGenAutoRules rules;
    rules.cadence_filter = false;
    rules.engage_below = false;
    rules.reach = false;
    rules.cause_backoff = false;
    rules.fill_hold = false;
    return rules;
}

// --- Engaging from full rate ---

// Below 90% of the refresh rate for two seconds (after the settle), Auto
// engages at 2x for the game's rate, not its late share: a game at 86% (one
// frame in six takes two refreshes, 17% late). With the rule off it stands
// by; a game at the refresh rate always does.
void TestEngagesBelowRefresh() {
    for (const bool rule : {true, false}) {
        g_test = std::string("engages below the refresh rate") + (rule ? "" : ", rule off");
        FrameGenAutoRules rules = RulesOff();
        rules.engage_below = rule;
        Sim sim(rules);
        sim.Changed();
        sim.Run(12.0, TicksAtFullRate({1, 1, 1, 1, 1, 2}));
        if (rule) {
            const double at = sim.FirstAt(2);
            Check(at >= 4.0 && at < 4.5, "engages 2 s after the 2 s settle (" + std::to_string(at) + " s)" + sim.Trace());
            Check(sim.highest == 2 && sim.Multiplier() == 2, "at 2x and stays" + sim.Trace());
            Check(sim.Lines("the game ran at").size() == 1 && sim.Lines("% of frames late").empty(),
                  "the log says the game's rate was why" + sim.Said());
            Check(sim.Lines("below 81.0 of 90.0").size() == 1, "against 90% of 90 Hz" + sim.Said());
        } else {
            Check(sim.highest == 1, "stands by" + sim.Trace());
        }
    }
    g_test = "engages below the refresh rate, at the refresh rate";
    Sim sim;
    sim.Changed();
    sim.Run(30.0, TicksAtFullRate({1}));
    Check(sim.highest == 1 && sim.log.empty(), "stands by" + sim.Trace());
}

// A rate 0.1 fps either side of the threshold (81 fps at 90 Hz; on a hosted
// CI runner the wall-clock test's turns at 89% measured 80.9 fps): below it
// engages on time, above it never does.
void TestRateAtThreshold() {
    for (const double fps : {80.9, 81.1}) {
        g_test = "rate " + std::to_string(fps).substr(0, 4) + " fps against 81";
        Sim sim;
        sim.Changed();
        sim.Run(60.0, Every(PerSecond(fps)));
        if (fps < 81.0) {
            const double at = sim.FirstAt(2);
            Check(at >= 4.0 && at < 4.1, "engages 2 s after the settle (" + std::to_string(at) + " s)" + sim.Trace());
            Check(sim.Lines("the game ran at 80.9 fps, below 81.0 of 90.0").size() == 1, "and says so" + sim.Said());
        } else {
            Check(sim.highest == 1 && sim.log.empty(), "never engages" + sim.Trace());
        }
    }
}

// The frames that broke the wall-clock test on a hosted CI runner: the frame
// of two refreshes slipping to three and the frame after it late too (2 of
// 6 late, 33%) is a game Auto steps up for by its late share, with the rate
// rule or without; as it should take them (1 of 6, 17%), only the rate rule
// engages, and for the rate.
void TestTwoRefreshFrameSlips() {
    for (const bool rule : {true, false}) {
        g_test = std::string("two-refresh frame slips to three") + (rule ? "" : ", rate rule off");
        FrameGenAutoRules rules = RulesOff();
        rules.engage_below = rule;
        Sim sim(rules);
        sim.Changed();
        sim.Run(6.0, TicksAtFullRate({2, 1, 1, 1, 1, 3}));
        const double at = sim.FirstAt(2);
        Check(at >= 2.0 && at < 2.2, "steps up as soon as the settle has 8 frames (" + std::to_string(at) + " s)" +
                                         sim.Trace());
        const auto late = sim.Lines("% of frames late; cause: sustained");
        Check(late.size() == 1 && sim.Lines("the game ran at").empty(), "for its late share" + sim.Said());
        const std::size_t percent = late.empty() ? 0 : std::stoul(late[0].substr(late[0].find("(") + 1));
        Check(percent > 30 && percent <= 40, "over 30% late (" + std::to_string(percent) + "%)");
    }
}

// More than 30% of the last second's frames late steps up, from any
// multiplier; 25% does not, nor do fewer than eight frames.
void TestLateShareStepsUp() {
    g_test = "late share";
    {
        Sim sim(RulesOff());
        sim.Changed();
        // 2x: frames of three refreshes are late (over 2.5), one in four.
        sim.Run(3.0, TicksAtFullRate({1}));
        Check(sim.highest == 1, "a game at the refresh rate stands by" + sim.Trace());
    }
    for (const auto& [name, game, steps] :
         std::vector<std::tuple<std::string, Sim::Game, bool>>{
             {"25% late at full rate", TicksAtFullRate({1, 1, 1, 2}), false},
             {"34% late at full rate", TicksAtFullRate({1, 2, 1, 2, 1, 1}), true},
             // Seven frames in a second at most: fewer than eight judge nothing.
             {"every frame late at full rate, 6 a second", Every(PerSecond(6.0)), false},
             {"every frame late at full rate, 8 a second", Every(PerSecond(8.0)), true},
         }) {
        g_test = "late share, " + name;
        Sim sim(RulesOff());
        sim.Changed();
        sim.Run(20.0, game);
        Check(steps ? sim.highest >= 2 : sim.highest == 1,
              std::string(steps ? "steps up" : "stays at full rate") + sim.Trace());
    }
    g_test = "late share, held at 2x then heavier";
    Sim sim(RulesOff());
    sim.Changed();
    sim.Run(8.0, Work(1.6));
    Check(sim.Multiplier() == 2 && sim.FirstAt(2) > 0.0, "a game of 1.6 refreshes is engaged at 2x" + sim.Trace());
    // Three refreshes a frame: late at 2x (2.5), on time at 3x.
    sim.Run(8.0, Work(2.6));
    Check(sim.Multiplier() == 3 && sim.highest == 3, "steps up to 3x and stays" + sim.Trace());
    // As soon as more than 30% of the last second's frames are late.
    const auto up = sim.Lines("2x -> 3x (");
    Check(up.size() == 1 && up[0].find("(33% of frames late; cause: sustained)") != std::string::npos,
          "the log says why" + sim.Said());
}

// --- Hovering at the threshold, the reach veto ---

// A game hovering at the threshold (turns of 87.5% and 92% of the refresh
// rate at full rate; held at 2x it has room and runs evenly) engages once
// and stays engaged: a probe at full rate holds only above 95%, so each
// fails and the next waits twice as long, up to 80 s. With the game's
// measured work (the reach rule) the engagement already shows full rate does
// not hold at that work: no probe at all while it stays what it was.
void Hover(bool reach) {
    g_test = std::string("hovering at the threshold") + (reach ? "" : ", by the margin alone");
    FrameGenAutoRules rules;
    rules.reach = reach;
    Sim sim(rules);
    // 9 ms of its own a frame (within reach of full rate's 11.1 ms) and
    // 4 ms of GPU work pending as each frame ends.
    sim.own_ms.assign(32, 9.0);
    sim.pending_ms.assign(32, 4.0);
    sim.Changed();
    // Turns of 4 s each, for five minutes.
    for (int turn = 0; turn < 75; ++turn) {
        sim.Run(4.0, TicksAtFullRate(turn % 2 == 0 ? std::vector<double>{1, 1, 1, 1, 1, 1, 2}
                                                   : std::vector<double>{1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 2}));
    }
    const auto ups = sim.Lines("automatic multiplier full rate -> 2x");
    const auto failed = std::count_if(ups.begin(), ups.end(),
                                      [](const std::string& line) { return line.find("the probe failed") != std::string::npos; });
    Check(sim.FirstAt(2) > 0.0 && sim.FirstAt(2) < 8.0, "engages within the first two turns" + sim.Trace());
    Check(sim.Lines("stays at full rate").empty() && failed == static_cast<std::ptrdiff_t>(ups.size()) - 1,
          "no probe at full rate holds: every return to 2x after the first is a failed probe" + sim.Trace());
    if (reach) {
        Check(sim.Probes() == 0, "no probe while the work is what it engaged at (" + std::to_string(sim.Probes()) +
                                     " probes)" + sim.Trace());
        const auto veto = sim.Lines("stays at 2x: full rate did not hold");
        Check(veto.size() == 1 && veto[0].find("9.0 ms own time and 4.0 ms GPU pending a frame") != std::string::npos,
              "the log says once why, with both measures" + sim.Said());
        Check(sim.Multiplier() == 2, "ends at 2x" + sim.Trace());
    } else {
        // Probes at 10 s, then backing off 20, 40, 80, 80... s from each failure.
        Check(sim.Probes() >= 4 && sim.Probes() <= 6, "a few probes in five minutes (" +
                                                           std::to_string(sim.Probes()) + ")" + sim.Trace());
        Check(sim.Lines("next probe in 20 s").size() == 1 && sim.Lines("next probe in 40 s").size() == 1 &&
                  sim.Lines("next probe in 80 s").size() >= 1 && sim.Lines("next probe in 160 s").empty(),
              "each failure doubles the back-off, up to 80 s" + sim.Said());
        double at_full_rate = 0.0;
        for (std::size_t i = 0; i + 1 < sim.changes.size(); ++i) {
            if (sim.changes[i].to == 1) at_full_rate += sim.changes[i + 1].at - sim.changes[i].at;
        }
        Check(at_full_rate < 0.1 * sim.Seconds(), "mostly engaged (" + std::to_string(at_full_rate) + " s at full rate)");
    }
}

void TestHovers() {
    Hover(true);
    Hover(false);
}

// A game its GPU holds to 83% of the refresh rate, evenly (no frame takes
// 1.25 refreshes): engaged at 2x for its rate, and not probed at full rate
// while neither measure of its work has come down. A lighter scene (both
// measures under 90% of what they were, and 0.5 ms less) is probed, and
// holds. Without the reach rule it probes at every back-off; without the
// rate rule it never engages.
void TestReachVeto() {
    struct Scenario {
        const char* name;
        bool engage_below;
        bool reach;
    };
    for (const Scenario& scenario : {Scenario{"all rules", true, true}, Scenario{"reach rule off", true, false},
                                     Scenario{"rate rule off", false, true}}) {
        g_test = std::string("GPU-bound below the refresh rate, ") + scenario.name;
        FrameGenAutoRules rules;
        rules.engage_below = scenario.engage_below;
        rules.reach = scenario.reach;
        Sim sim(rules);
        sim.own_ms.assign(32, 2.0);
        sim.pending_ms.assign(32, 13.0);
        sim.Changed();
        const Sim::Game gpu_bound = [](std::uint32_t multiplier, std::uint64_t) {
            return multiplier >= 2 ? Refreshes(multiplier) : Refreshes(1.0 / 0.83);
        };
        sim.Run(60.0, gpu_bound);
        const std::size_t heavy_probes = sim.Probes();
        if (!scenario.engage_below) {
            Check(sim.highest == 1, "stands by at 83% as before" + sim.Trace());
            continue;
        }
        Check(sim.FirstAt(2) > 0.0 && sim.FirstAt(2) < 5.0, "engages at 2x" + sim.Trace());
        if (!scenario.reach) {
            Check(heavy_probes >= 2, "probes full rate at every back-off (" + std::to_string(heavy_probes) + ")" +
                                         sim.Trace());
            continue;
        }
        Check(heavy_probes == 0 && sim.Lines("stays at 2x: full rate did not hold").size() == 1,
              "no probe while the GPU could not hold full rate, said once" + sim.Trace());
        // Its own time down by a fifth, but by less than the measures' noise
        // (0.5 ms): still refused.
        sim.own_ms.assign(32, 1.6);
        sim.Run(20.0, gpu_bound);
        Check(sim.Probes() == 0, "a measure down by less than 0.5 ms is noise" + sim.Trace());
        sim.own_ms.assign(32, 2.0);
        // A lighter scene: its GPU work a third.
        sim.pending_ms.assign(32, 4.0);
        const Sim::Game lighter = [](std::uint32_t multiplier, std::uint64_t) {
            return multiplier >= 2 ? Refreshes(multiplier) : kRefresh;
        };
        sim.Run(30.0, lighter);
        Check(sim.Multiplier() == 1 && sim.Probes() == 1 && sim.Lines("stays at full rate: the probe held").size() == 1,
              "a lighter scene is probed and holds full rate" + sim.Trace());
    }
}

// --- Probing down ---

// At 3x behind a long back-off with the game's work far inside 2x (both
// measures present): once its frames run steady it probes 2x early and
// holds it. Without the reach rule, or with one measure missing, it waits
// for the back-off.
void TestEarlyProbe() {
    for (const int variant : {0, 1, 2}) {
        g_test = std::string("early probe") + (variant == 1 ? ", rule off" : variant == 2 ? ", no GPU measure" : "");
        FrameGenAutoRules rules;
        rules.reach = variant != 1;
        FrameGenAutoController::Policy policy;
        policy.initial_backoff = 80s;
        Sim sim(rules, policy);
        sim.Changed();
        sim.Run(10.0, Work(2.6));
        Check(sim.Multiplier() == 3, "a heavy scene takes it to 3x" + sim.Trace());
        const double heavy_until = sim.Seconds();
        // Light: 6 ms of its own and 8 ms pending, where 2x allows 22.2.
        sim.own_ms.assign(32, 6.0);
        if (variant != 2) sim.pending_ms.assign(32, 8.0);
        sim.Run(30.0, Work(0.5));
        double down = -1.0;
        for (const Sim::Change& change : sim.changes) {
            if (change.at > heavy_until && change.to == 2) {
                down = change.at - heavy_until;
                break;
            }
        }
        if (variant == 0) {
            Check(down > 0.0 && down < 6.0 && sim.Multiplier() == 2,
                  "probes 2x after its steady stretch and holds it (" + std::to_string(down) + " s)" + sim.Trace());
            Check(sim.Lines("probing a lower multiplier early: 6.0 ms own time and 8.0 ms GPU pending a frame")
                              .size() == 1 &&
                      sim.Lines("stays at 2x: the probe held").size() == 1,
                  "the log gives the estimate that allowed it" + sim.Said());
        } else {
            Check(down < 0.0 && sim.Multiplier() == 3, "stays at 3x for the back-off" + sim.Trace());
        }
    }
}

// Late at the highest multiplier with the game's own time within reach of
// one step down: after the back-off it probes that step.
void TestLeavesLateCeiling() {
    g_test = "late at the ceiling";
    FrameGenAutoRules rules = RulesOff();
    Sim sim(rules);
    sim.memory_ceiling = 3;
    sim.own_ms.assign(32, 16.0);
    sim.Changed();
    // Five refreshes of frame time: late at 3x, which is as high as it goes.
    sim.Run(30.0, Work(4.2));
    Check(sim.highest == 3, "steps up to the ceiling, 3x" + sim.Trace());
    const auto probe = sim.Lines("3x -> 2x (probing a lower multiplier: ");
    Check(!probe.empty() && probe[0].find("with no higher one to step to") != std::string::npos,
          "probes 2x after the back-off" + sim.Said());
}

// A probe the game cannot hold returns promptly: its own switch settles
// 250 ms, and it is judged after a further half second on 16 frames at
// least, not after the 2 s settle of any other change. Each failure doubles
// the wait for the next.
void TestFailedProbeReturnsPromptly() {
    g_test = "failed probe returns promptly";
    Sim sim(RulesOff());
    sim.Changed();
    // 1.6 refreshes of work: on time at 2x, every frame late at full rate.
    sim.Run(80.0, Work(1.6));
    std::vector<double> lasted;
    for (std::size_t i = 0; i + 1 < sim.changes.size(); ++i) {
        if (sim.changes[i].to == 1) lasted.push_back(sim.changes[i + 1].at - sim.changes[i].at);
    }
    // Probes 10, 20 and 40 s after each return to 2x.
    Check(lasted.size() == 3, std::to_string(lasted.size()) + " probes" + sim.Trace());
    for (const double seconds : lasted) {
        Check(seconds >= 0.75 && seconds < 0.8, "lasted " + std::to_string(seconds) + " s" + sim.Trace());
    }
}

// A switch to a lower multiplier that costs a few late frames in a row (the
// game's frame time catching up with its new period), then steady frames,
// does not fail a probe the game can hold: at the switch, or as its short
// settle ends (where the first eight frames judged would be half late).
void TestProbeSurvivesTransition() {
    for (const auto after : {0ms, 240ms, 300ms, 700ms}) {
        g_test = "probe transition, four late frames " + std::to_string(after.count()) + " ms after the switch";
        Sim sim(RulesOff());
        sim.Changed();
        sim.Run(6.0, Work(1.6));
        Check(sim.Multiplier() == 2, "engaged at 2x" + sim.Trace());
        // Light from here; four late frames `after` into the probe.
        std::optional<TimePoint> probed;
        int late = 0;
        sim.Run(40.0, [&](std::uint32_t multiplier, std::uint64_t) {
            if (multiplier >= 2) return Refreshes(multiplier);
            if (!probed) probed = sim.now;
            if (sim.now - *probed >= after && late < 4) {
                ++late;
                return Refreshes(2);
            }
            return kRefresh;
        });
        Check(probed.has_value() && sim.Multiplier() == 1 && sim.Probes() == 1 &&
                  sim.Lines("stays at full rate: the probe held").size() == 1,
              "the probe holds" + sim.Trace());
    }
}

// --- Causes: hitches and mode switches ---

// One hitch at 2x: a frame of 0.7 s (past the pause limit, left out), then
// four frames of 36 ms as the game catches up (late at 2x), then steady.
void Hitch(Sim& sim) {
    sim.Frame(700ms);
    for (int i = 0; i < 4; ++i) sim.Frame(Refreshes(4));
}

// A hitch steps Auto up (the few frames the second holds after it are mostly
// late); the step is put down to it, and checked again after a few seconds
// (its steady stretch first) rather than after the long back-off failed
// probes left. A second hitch within 30 s backs off as sustained lateness
// does. With the rule off the step waits out the back-off.
void TestHitchStepsBackSoon() {
    struct Scenario {
        const char* name;
        bool reach;
        bool cause_backoff;
    };
    for (const Scenario& scenario : {Scenario{"all rules", true, true}, Scenario{"by its cause alone", false, true},
                                     Scenario{"rule off", false, false}}) {
        g_test = std::string("hitch, ") + scenario.name;
        FrameGenAutoRules rules;
        rules.reach = scenario.reach;
        rules.cause_backoff = scenario.cause_backoff;
        FrameGenAutoController::Policy policy;
        policy.initial_backoff = 80s; // as failed probes leave it
        Sim sim(rules, policy);
        // A fixed number of generated frames: a hitch still steps up there
        // (just in time it does not: TestHoldsRateItKeeps).
        sim.fills_gaps = false;
        sim.Changed();
        sim.Run(8.0, Work(1.6));
        sim.Run(3.0, Work(0.5));
        Check(sim.Multiplier() == 2, "holds 2x" + sim.Trace());
        Hitch(sim);
        const double stepped = sim.Seconds();
        Check(sim.Multiplier() == 3 && sim.changes.back().at == stepped,
              "the hitch's last late frame steps it up to 3x" + sim.Trace());
        Check(sim.Lines("cause: transient, a frame of 0.70 s").size() == 1, "put down to the hitch" + sim.Said());
        sim.Run(12.0, Work(0.5));
        double back = -1.0;
        for (const Sim::Change& change : sim.changes) {
            if (change.at > stepped && change.from == 3 && change.to == 2) back = change.at - stepped;
        }
        if (scenario.cause_backoff) {
            // The 2 s settle and the 5 s steady stretch (a frame of 3x after it).
            Check(back >= 7.0 && back < 7.1 && sim.Multiplier() == 2,
                  "probes 2x after its settle and steady stretch (" + std::to_string(back) + " s after the step)" +
                      sim.Trace());
            Check(sim.Lines("checked again in 3 s").size() == 1, "the log names the short check" + sim.Said());
        } else {
            Check(back < 0.0 && sim.Multiplier() == 3, "stays at 3x for the back-off" + sim.Trace());
        }
        if (scenario.cause_backoff && !scenario.reach) {
            sim.Run(12.0, Work(0.5));
            Check(sim.Lines("stays at 2x: the probe held").size() == 1, "the probe holds" + sim.Said());
            Hitch(sim);
            const double again = sim.Seconds();
            sim.Run(20.0, Work(0.5));
            Check(sim.Multiplier() == 3 && sim.Lines("(the second within 30 s)").size() == 1 &&
                      sim.changes.back().at == again,
                  "a second hitch within 30 s backs off as sustained lateness" + sim.Trace());
        }
    }
}

// --- Holding a multiplier the game keeps up with ---

// Engaged at `from` or above each frame takes that many refreshes; below it,
// ticks[i % size]: what a game does between two multipliers' rates.
Sim::Game TicksBelow(std::uint32_t from, std::vector<double> ticks) {
    return [from, ticks](std::uint32_t multiplier, std::uint64_t index) {
        return multiplier >= from ? Refreshes(multiplier) : Refreshes(ticks[index % ticks.size()]);
    };
}

// Just in time every refresh shows a new image whatever a real frame takes,
// so Auto steps up for the game's rate, not for late frames: at 2x a game at
// 38.6 fps (a third of its frames late) stays, and is not held to 30. With
// the rule off, or with a fixed number of generated frames, it steps up as
// before. A game that cannot keep 36 fps still goes to 3x, a second later.
void TestHoldsRateItKeeps() {
    for (const int variant : {0, 1, 2}) {
        g_test = std::string("holds a rate it keeps") + (variant == 1   ? ", rule off"
                                                         : variant == 2 ? ", fixed number of generated frames"
                                                                        : "");
        FrameGenAutoRules rules;
        rules.fill_hold = variant != 1;
        Sim sim(rules);
        sim.lowest = 2;
        sim.fills_gaps = variant != 2;
        sim.Changed();
        sim.Run(60.0, TicksBelow(3, {2, 2, 3}));
        if (variant == 0) {
            Check(sim.highest == 2 && sim.Multiplier() == 2, "stays at 2x for a minute" + sim.Trace());
        } else {
            Check(sim.highest == 3 && sim.Lines("2x -> 3x (").size() >= 2, "goes up to 3x again and again" + sim.Trace());
        }
    }

    g_test = "leaves a rate it does not keep";
    {
        Sim sim;
        sim.lowest = 2;
        sim.Changed();
        sim.Run(4.0, Work(0.5));
        const double heavy = sim.Seconds();
        sim.Run(8.0, Work(2.6));
        const double at = sim.FirstAt(3) - heavy;
        // The rate's second and fill_below's.
        Check(sim.Multiplier() == 3 && at > 1.0 && at < 2.1,
              "30 fps at 2x steps up to 3x (" + std::to_string(at) + " s)" + sim.Trace());
        const auto up = sim.Lines("2x -> 3x (");
        Check(up.size() == 1 && up[0].find("% of frames late, the game at 3") != std::string::npos,
              "the log gives the game's rate" + sim.Said());
    }

    // Hovering just above the limit (37.1 fps, 43% late): held at 2x it
    // stays; from 3x its probes fail on the margin, each backing off, rather
    // than holding for a while and stepping up again.
    g_test = "margin of a probe";
    const std::vector<double> hovering = {2, 3, 2, 3, 2, 3, 2};
    {
        Sim sim;
        sim.lowest = 2;
        sim.Changed();
        sim.Run(60.0, TicksBelow(3, hovering));
        Check(sim.highest == 2, "held at 2x it stays" + sim.Trace());
    }
    {
        Sim sim;
        sim.lowest = 2;
        sim.Changed();
        sim.Run(8.0, Work(2.6));
        Check(sim.Multiplier() == 3, "a heavy scene takes it to 3x" + sim.Trace());
        sim.Run(120.0, TicksBelow(3, hovering));
        Check(sim.Lines("stays at 2x: the probe held").empty() && sim.Lines("the probe failed").size() >= 2 &&
                  sim.Probes() <= 5,
              "its probes fail and back off" + sim.Trace());
        Check(sim.Lines("the probe failed: the game averaged 37.").size() == sim.Lines("the probe failed").size(),
              "on their average" + sim.Said());
    }

    // A probe is judged as the multiplier it tries will be: a short dip ends
    // none (Star Citizen, 2026-12-21: 13 s at 42.5 fps, then a dip to 37.6),
    // a second below the rate does.
    struct Dip {
        const char* name;
        std::uint32_t from; // probed from here
        std::vector<double> steady;
        double dip;       // refreshes a frame
        int dip_frames;
        double heavy;     // what takes Auto up to `from`
    };
    for (const Dip& scenario : {Dip{"2x, a dip under 36 fps", 3, {2, 2, 2, 2, 2, 2, 2, 3}, 3, 22, 2.6},
                                Dip{"2x, a dip to 37 fps", 3, {2, 2, 2, 2, 2, 2, 2, 3}, 3, 14, 2.6},
                                Dip{"3x, a dip under 24 fps", 4, {3, 3, 3, 3, 3, 4}, 4, 16, 3.6}}) {
        g_test = std::string("a dip in a probe to ") + scenario.name;
        Sim sim;
        sim.lowest = scenario.from - 1;
        sim.Changed();
        sim.Run(8.0, Work(scenario.heavy));
        Check(sim.Multiplier() == scenario.from, "a heavy scene takes it up" + sim.Trace());
        std::optional<TimePoint> probed;
        int dipped = 0;
        double lowest_rate = 1000.0;
        sim.Run(60.0, [&](std::uint32_t multiplier, std::uint64_t index) {
            if (multiplier >= scenario.from) return Refreshes(multiplier);
            if (!probed) probed = sim.now;
            if (sim.now - *probed > 8s && dipped < scenario.dip_frames) {
                ++dipped;
                return Refreshes(scenario.dip);
            }
            return Refreshes(scenario.steady[index % scenario.steady.size()]);
        }, [&] {
            if (probed && sim.now - *probed > 2s) {
                std::deque<TimePoint> stamps = sim.app_frames;
                lowest_rate = std::min(lowest_rate, framegen_auto::RatePerSecond(stamps, sim.now));
            }
            return false;
        });
        const std::string kept = "stays at " + std::to_string(scenario.from - 1) + "x: the probe held";
        Check(dipped == scenario.dip_frames && sim.Probes() == 1 && sim.Lines(kept).size() == 1 &&
                  sim.Multiplier() == scenario.from - 1,
              "the first probe holds (lowest rate " + std::to_string(lowest_rate) + " fps)" + sim.Trace());
        // The scene did reach below what a probe used to be ended for.
        Check(lowest_rate < 1e9 / kRefreshNs / ((scenario.from - 1) * framegen_auto::kLateFactor) * 1.05,
              "the dip is one (" + std::to_string(lowest_rate) + " fps)");
    }
    g_test = "a probe the game cannot hold";
    {
        Sim sim;
        sim.lowest = 2;
        sim.Changed();
        // 32 fps at 2x.
        sim.Run(60.0, TicksBelow(3, {3, 3, 3, 3, 2}));
        std::vector<double> lasted;
        for (std::size_t i = 1; i + 1 < sim.changes.size(); ++i) {
            if (sim.changes[i].to == 2) lasted.push_back(sim.changes[i + 1].at - sim.changes[i].at);
        }
        Check(lasted.size() >= 2 && sim.Lines("stays at 2x: the probe held").empty(), "its probes fail" + sim.Trace());
        for (const double seconds : lasted) {
            // Judged from 0.75 s on, below for a second.
            Check(seconds >= 1.7 && seconds < 2.1, "lasted " + std::to_string(seconds) + " s" + sim.Trace());
        }
    }

    // One hitch, and frames late after it, steps nothing up.
    g_test = "one hitch at 2x";
    {
        Sim sim;
        sim.lowest = 2;
        sim.Changed();
        sim.Run(8.0, Work(0.5));
        Hitch(sim);
        sim.Run(8.0, Work(0.5));
        Check(sim.highest == 2, "stays at 2x" + sim.Trace());
    }

    // From 3x, with the rule or without it: 27 fps is above what 3x stands
    // for (24), 22.5 is not.
    for (const bool rule : {true, false}) {
        g_test = std::string("3x to 4x") + (rule ? "" : ", rule off");
        FrameGenAutoRules rules;
        rules.fill_hold = rule;
        Sim sim(rules);
        sim.lowest = 3;
        sim.Changed();
        sim.Run(30.0, TicksBelow(4, {3, 3, 4}));
        Check(sim.highest == 3, "27 fps stays at 3x" + sim.Trace());
        sim.Run(8.0, Work(3.6));
        Check(sim.Multiplier() == 4, "22.5 fps steps up to 4x" + sim.Trace());
    }
}

// A frame late around a swapchain being made counts toward the late share
// without the cadence filter: the step it causes is a mode switch's, checked
// again soon.
void TestModeSwitchCause() {
    g_test = "mode switch cause";
    FrameGenAutoRules rules;
    rules.cadence_filter = false;
    FrameGenAutoController::Policy policy;
    policy.initial_backoff = 80s;
    Sim sim(rules, policy);
    sim.fills_gaps = false; // as TestHitchStepsBackSoon
    sim.Changed();
    sim.Run(8.0, Work(1.6));
    sim.Run(3.0, Work(0.5));
    Check(sim.Multiplier() == 2, "holds 2x" + sim.Trace());
    // Frames of 150 ms (no pause) as the swapchain is made: late at 2x, and
    // over 30% of the second's frames by the fifth.
    sim.Swapchain();
    for (int i = 0; i < 8 && sim.Multiplier() == 2; ++i) sim.Frame(150ms);
    Check(sim.Multiplier() == 3 && sim.Lines("cause: mode switch, the game made or destroyed a swapchain").size() == 1 &&
              sim.Lines("checked again in 3 s").size() == 1,
          "steps up for the mode switch, checked again soon" + sim.Trace());
}

// --- The cadence filter ---

// Frames that say nothing about the game's load stay out of the cadence: a
// stretch without a projection layer late at 2x, a pause every third frame,
// frames late while the game makes swapchains. Auto stays at 2x and counts
// them; with the rule off each steps up.
void TestCadenceFilter() {
    enum Kind { kNoProjection, kPauses, kSwapchains };
    for (const Kind kind : {kNoProjection, kPauses, kSwapchains}) {
        for (const bool filter : {true, false}) {
            g_test = std::string("cadence filter, ") +
                     (kind == kNoProjection ? "no projection layer" : kind == kPauses ? "pauses" : "swapchains") +
                     (filter ? "" : ", rule off");
            FrameGenAutoRules rules = RulesOff();
            rules.cadence_filter = filter;
            FrameGenAutoController::Policy policy;
            policy.initial_backoff = 30s; // no probe down within the test
            Sim sim(rules, policy);
            sim.Changed();
            sim.Run(6.0, Work(1.6));
            Check(sim.Multiplier() == 2, "engaged at 2x" + sim.Trace());
            if (kind == kNoProjection) {
                sim.renderable = false;
                sim.Run(3.0, Work(3.4));
                sim.renderable = true;
            } else if (kind == kPauses) {
                sim.Run(3.0, [](std::uint32_t multiplier, std::uint64_t index) {
                    return index % 3 == 0 ? Ns(256ms) : Refreshes(multiplier);
                });
            } else {
                // A swapchain every four frames, two frames of 150 ms with each.
                sim.Run(3.0, [&](std::uint32_t multiplier, std::uint64_t index) {
                    if (index % 4 == 0) sim.Swapchain();
                    return index % 4 < 2 ? Ns(150ms) : Refreshes(multiplier);
                });
            }
            const std::uint32_t after_stretch = sim.highest;
            sim.Run(1.5, Work(1.6));
            if (filter) {
                Check(after_stretch == 2 && sim.highest == 2 && sim.Multiplier() == 2,
                      "not stepped up, and resumes at 2x" + sim.Trace());
                const std::uint64_t counted = kind == kNoProjection ? sim.left_no_projection
                                              : kind == kPauses     ? sim.left_pause
                                                                    : sim.left_swapchain;
                Check(counted >= 5, "counted as left out (" + std::to_string(counted) + ")");
            } else {
                Check(sim.highest >= 3, "every frame counted, the stretch steps it up" + sim.Trace());
                Check(sim.left_no_projection + sim.left_pause + sim.left_swapchain == 0, "nothing left out");
            }
        }
    }
}

// A game below the refresh rate while it makes a swapchain every 900 ms (a
// switch of modes) is not engaged for while that lasts; one that keeps at it
// past swapchain_churn_max (8 s) is judged as any game.
void TestRateWaitsForSwapchains() {
    g_test = "rate rule waits for swapchains";
    Sim sim;
    sim.Changed();
    TimePoint made = sim.now;
    sim.Swapchain();
    sim.Run(20.0, TicksAtFullRate({1, 1, 1, 1, 1, 2}), [&] {
        if (sim.now - made >= 900ms) {
            made = sim.now;
            sim.Swapchain();
        }
        return false;
    });
    const double at = sim.FirstAt(2);
    Check(at > 8.0 && at < 11.0, "engaged once making them is how the game runs, not before (" + std::to_string(at) +
                                     " s)" + sim.Trace());
}

// --- Lowest rate, holds, memory ---

// A profile's lowest rate (2x): a game holding the refresh rate is engaged
// at once and never probed to full rate. Turned off, full rate is probed and
// holds. Not near the video memory budget.
void TestLowestRate() {
    g_test = "lowest rate";
    Sim sim;
    sim.lowest = 2;
    sim.Changed();
    sim.Run(60.0, Work(0.5));
    Check(sim.FirstAt(2) >= 0.0 && sim.FirstAt(2) < 0.05 && sim.changes.size() == 1 && sim.Multiplier() == 2,
          "engaged at 2x at once and never back to full rate" + sim.Trace());
    Check(sim.Lines("full rate -> 2x (the profile's lowest rate)").size() == 1, "the log says why" + sim.Said());
    sim.lowest = 0;
    sim.Run(30.0, Work(0.5));
    Check(sim.Multiplier() == 1 && sim.Lines("stays at full rate: the probe held").size() == 1,
          "turned off, full rate is probed and holds" + sim.Trace());

    g_test = "lowest rate, 3x under a ceiling of 2x";
    Sim capped;
    capped.lowest = 3;
    capped.memory_ceiling = 2;
    capped.Run(1.0, Work(0.5));
    Check(capped.Multiplier() == 2 && capped.highest == 2, "no higher than the memory ceiling" + capped.Trace());

    g_test = "lowest rate, memory pressure";
    Sim pressed;
    pressed.lowest = 2;
    pressed.memory_pressure = true;
    pressed.Run(5.0, Work(0.5));
    Check(pressed.highest == 1, "not near the video memory budget" + pressed.Trace());
}

// Near the video memory budget Auto steps down to the presenter's ceiling at
// once, and says so (the presenter logs the budget after the line).
void TestMemoryPressure() {
    g_test = "memory pressure";
    Sim sim(RulesOff());
    sim.Changed();
    sim.Run(10.0, Work(3.4));
    Check(sim.Multiplier() == 4, "a heavy game at 4x" + sim.Trace());
    sim.memory_pressure = true;
    sim.memory_ceiling = 3;
    sim.Frame(Refreshes(4));
    Check(sim.Multiplier() == 3 && sim.Lines("4x -> 3x: process video memory is near its budget").size() == 1,
          "steps down to the ceiling" + sim.Trace());
    sim.Run(10.0, Work(3.4));
    Check(sim.highest == 4 && sim.Multiplier() == 3, "and steps no higher while it lasts" + sim.Trace());
}

// The runtime holding frames to half rate while engaged: back to full rate,
// held there (late frames step nothing) for 10 s, then 20 s the next time.
void TestRuntimeHalving() {
    g_test = "runtime halving";
    Sim sim(RulesOff());
    sim.Changed();
    sim.Run(6.0, Work(1.6));
    Check(sim.Multiplier() == 2, "engaged at 2x" + sim.Trace());
    sim.runtime_halving = true;
    sim.halving_confirmed_at = sim.now;
    sim.Frame(Refreshes(2));
    Check(sim.Multiplier() == 1 && sim.Lines("2x -> full rate: the runtime holds frames to half rate; frames pass "
                                             "straight through, retrying in 10 s.")
                                           .size() == 1,
          "back to full rate" + sim.Trace());
    const double held_at = sim.Seconds();
    sim.Run(30.0, Work(1.6), [&] { return sim.Multiplier() == 2; });
    const double held = sim.Seconds() - held_at;
    Check(held >= 10.0 && held < 11.0, "held 10 s (" + std::to_string(held) + " s)" + sim.Trace());
    sim.halving_confirmed_at = sim.now + 1ns;
    sim.Run(0.5, Work(1.6));
    Check(sim.Lines("retrying in 20 s").size() == 1, "the next hold is twice as long" + sim.Said());
}

// Inline (no presenter thread), engaged cycles that start late hold the
// game's frame thread: back to full rate for 60 s.
void TestInlineGivesUp() {
    g_test = "inline cycles late";
    Sim sim(RulesOff());
    sim.threaded_when_engaged = false;
    sim.Changed();
    sim.Run(6.0, Work(1.6));
    Check(sim.Multiplier() == 2, "engaged at 2x" + sim.Trace());
    sim.started_late = true;
    sim.Run(3.0, Work(2.6), [&] { return sim.Multiplier() == 1; });
    sim.started_late = false;
    Check(sim.Multiplier() == 1 && sim.Lines("generated cycles kept starting late").size() == 1,
          "gives up to full rate" + sim.Trace());
    const double at = sim.Seconds();
    sim.Run(70.0, Work(1.6), [&] { return sim.Multiplier() == 2; });
    Check(sim.Seconds() - at >= 60.0 && sim.Seconds() - at < 61.0,
          "held at full rate for 60 s (" + std::to_string(sim.Seconds() - at) + " s)" + sim.Trace());
}

// Turned off and on: full rate and the first back-off again.
void TestReenableStartsFresh() {
    g_test = "re-enable";
    FrameGenAutoRules rules = RulesOff();
    Sim sim(rules);
    sim.Changed();
    sim.Run(120.0, Work(1.1)); // 2x, every probe failing: the back-off doubles
    Check(sim.Multiplier() == 2 && sim.controller.ProbeBackoff() == 80s, "2x behind an 80 s back-off" + sim.Trace());
    sim.controller.Reenable();
    sim.Changed();
    Check(sim.Multiplier() == 1 && sim.controller.ProbeBackoff() == 10s, "full rate, the first back-off");
}

// --- Determinism ---

// The same frames at the same times give the same decisions, every time.
void TestDeterministic() {
    g_test = "deterministic";
    const auto run = [] {
        FrameGenAutoRules rules;
        rules.reach = false;
        Sim sim(rules);
        sim.own_ms.assign(32, 9.0);
        sim.Changed();
        for (int turn = 0; turn < 20; ++turn) {
            sim.Run(4.0, TicksAtFullRate(turn % 2 ? std::vector<double>{1, 1, 1, 1, 1, 1, 2}
                                                  : std::vector<double>{1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 2}));
            Hitch(sim);
        }
        return sim.Trace();
    };
    const std::string first = run();
    for (int i = 0; i < 5; ++i) {
        Check(run() == first, "run " + std::to_string(i + 2) + " decides as the first");
    }
}

// FrameGenAutoLoad: medians, and a measure only once there are enough.
void TestLoad() {
    g_test = "load";
    const std::vector<double> own = {5, 1, 9, 3, 7, 2, 8, 4};
    const std::vector<double> pending = {10, 10, 10, 10, 10, 10, 10};
    FrameGenAutoLoad load = FrameGenAutoLoad::Of(true, own, pending);
    Check(load.busy && load.own_ms == 5.0 && !load.pending, "own time from 8 samples, pending not from 7");
    Check(!FrameGenAutoLoad::Of(true, own, pending, 16).busy, "16 asked for, 8 there");
    Check(!FrameGenAutoLoad::Of(false, own, pending).busy, "nothing inline");
    Check(load.Text() == "5.0 ms own time a frame", "text: " + load.Text());
}

} // namespace
} // namespace depthxr

int main() {
    using namespace depthxr;
    const auto started = std::chrono::steady_clock::now();
    TestEngagesBelowRefresh();
    TestRateAtThreshold();
    TestTwoRefreshFrameSlips();
    TestLateShareStepsUp();
    TestHovers();
    TestReachVeto();
    TestEarlyProbe();
    TestLeavesLateCeiling();
    TestFailedProbeReturnsPromptly();
    TestProbeSurvivesTransition();
    TestHitchStepsBackSoon();
    TestHoldsRateItKeeps();
    TestModeSwitchCause();
    TestCadenceFilter();
    TestRateWaitsForSwapchains();
    TestLowestRate();
    TestMemoryPressure();
    TestRuntimeHalving();
    TestInlineGivesUp();
    TestReenableStartsFresh();
    TestDeterministic();
    TestLoad();
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
    if (g_failures) {
        std::cerr << g_failures << " of " << g_checks << " checks failed" << std::endl;
        return 1;
    }
    std::cout << "depthxr_framegen_auto_tests passed (" << g_checks << " checks, " << static_cast<int>(ms) << " ms)\n";
    return 0;
}
