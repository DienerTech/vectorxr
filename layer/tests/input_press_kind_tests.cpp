// Long and double presses (input_press_kinds.h): what each binding of an input
// reads over time, polled as features poll, and how configs declare them.

#include "depthxr/config_parser.h"
#include "depthxr/input_devices.h"
#include "depthxr/input_modifiers.h"
#include "depthxr/input_press_kinds.h"
#include "depthxr/settings_resolver.h"

#include <chrono>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <string>
#include <utility>
#include <vector>

namespace {

using Clock = depthxr::PressKindTracker::Clock;
using depthxr::PressKind;

int g_failures = 0;

void Expect(bool condition, const std::string& message) {
    if (!condition) {
        std::cerr << "FAILED: " << message << '\n';
        ++g_failures;
    }
}

constexpr const char* kStick = "{11111111-0000-0000-0000-000000000001}";
constexpr const char* kThrottle = "{22222222-0000-0000-0000-000000000002}";

depthxr::InputModifier Modifier(const std::string& guid, const std::string& path) {
    depthxr::InputModifier modifier;
    modifier.device_guid = guid;
    modifier.input_path = path;
    return modifier;
}

depthxr::InputBinding Device(const std::string& guid,
                             const std::string& path,
                             PressKind kind = PressKind::Normal,
                             std::vector<depthxr::InputModifier> modifiers = {}) {
    depthxr::InputBinding binding;
    binding.type = depthxr::InputBindingType::Device;
    binding.device_guid = guid;
    binding.input_path = path;
    binding.press_kind = kind;
    binding.modifiers = std::move(modifiers);
    return binding;
}

depthxr::InputBinding B(PressKind kind = PressKind::Normal) {
    return Device(kStick, "button-2", kind);
}

// Milliseconds from an arbitrary start.
Clock::time_point At(int ms) {
    return Clock::time_point{} + std::chrono::hours(1) + std::chrono::milliseconds(ms);
}

// The intervals [start, end) a binding read down, in ms.
using Downs = std::vector<std::pair<int, int>>;

// Whether one of the presses [start, end) holds the input at `ms`.
bool HeldAt(const Downs& presses, int ms) {
    for (const auto& [start, end] : presses) {
        if (ms >= start && ms < end) {
            return true;
        }
    }
    return false;
}

struct Run {
    std::vector<Downs> downs; // one per binding
};

// Polls every binding every `step` ms from 0 to `until`, as the features do,
// with the input held during `presses`. `polled(ms, index)` says whether that
// binding's feature polls at that time (all of them by default).
Run Poll(depthxr::PressKindTracker& tracker,
         const std::vector<depthxr::InputBinding>& bindings,
         const Downs& presses,
         int until,
         int step = 30,
         const depthxr::PressTimings& timings = {},
         const std::function<bool(int, std::size_t)>& polled = {}) {
    Run run;
    run.downs.resize(bindings.size());
    std::vector<bool> down(bindings.size(), false);
    // The features have polled before the first press, as they do from a
    // session's start: each binding is known.
    for (const depthxr::InputBinding& binding : bindings) {
        tracker.Reads(binding, false, timings, At(-step));
    }
    for (int ms = 0; ms <= until; ms += step) {
        const bool acts = HeldAt(presses, ms);
        for (std::size_t index = 0; index < bindings.size(); ++index) {
            if (polled && !polled(ms, index)) {
                continue;
            }
            const bool reads = tracker.Reads(bindings[index], acts, timings, At(ms));
            if (reads && !down[index]) {
                run.downs[index].push_back({ms, -1});
            } else if (!reads && down[index]) {
                run.downs[index].back().second = ms;
            }
            down[index] = reads;
        }
    }
    return run;
}

std::string Show(const Downs& downs) {
    std::string text = "[";
    for (const auto& [start, end] : downs) {
        text += " " + std::to_string(start) + "-" + std::to_string(end);
    }
    return text + " ]";
}

void ExpectDowns(const Downs& actual, const Downs& expected, const std::string& message) {
    Expect(actual == expected, message + ": got " + Show(actual) + ", expected " + Show(expected));
}

// Pulses: one down read starting at `start`, kPulse long (the first poll at
// or past it ends it).
void ExpectPulse(const Downs& actual, int start, const std::string& message) {
    ExpectDowns(actual, {{start, start + 120}}, message);
}

void TestANormalBindingAloneReadsAsItsInput() {
    depthxr::PressKindTracker tracker;
    const Run run = Poll(tracker, {B()}, {{100, 400}}, 900);
    ExpectDowns(run.downs[0], {{120, 420}}, "alone, B reads as its input, at once");
    Expect(tracker.Idle(), "no long or double binding read: the tracker keeps nothing");
}

void TestLongPress() {
    depthxr::PressKindTracker tracker;
    const std::vector<depthxr::InputBinding> bindings{B(), B(PressKind::Long)};
    Run run = Poll(tracker, bindings, {{0, 1000}}, 1500);
    ExpectDowns(run.downs[1], {{510, 1020}}, "held 1 s: B long reads down from 500 ms to the release");
    ExpectDowns(run.downs[0], {}, "held 1 s: B does not act");

    depthxr::PressKindTracker tap_tracker;
    run = Poll(tap_tracker, bindings, {{0, 200}}, 800);
    ExpectDowns(run.downs[1], {}, "tapped: B long does not act");
    ExpectPulse(run.downs[0], 210, "tapped: B pulses at the release, without waiting");

    // Released past the threshold (at 495 ms, seen at 510) before B long was
    // read down (at 480 ms it was not yet): B acts, the press is not lost.
    depthxr::PressKindTracker boundary;
    run = Poll(boundary, bindings, {{0, 495}}, 1000);
    ExpectDowns(run.downs[1], {}, "released at 495 ms: B long never read it down");
    ExpectPulse(run.downs[0], 510, "released at 495 ms: B pulses");

    // Released just short of the threshold: still a normal press.
    depthxr::PressKindTracker short_tracker;
    run = Poll(short_tracker, bindings, {{0, 480}}, 1000);
    ExpectDowns(run.downs[1], {}, "released at 480 ms: B long does not act");
    ExpectPulse(run.downs[0], 480, "released at 480 ms: B pulses");
}

void TestALongBindingAlone() {
    depthxr::PressKindTracker tracker;
    const Run run = Poll(tracker, {B(PressKind::Long)}, {{0, 300}, {600, 1400}}, 1800);
    ExpectDowns(run.downs[0], {{1110, 1410}}, "B long alone: only the hold past 500 ms acts");
}

void TestDoublePress() {
    const std::vector<depthxr::InputBinding> bindings{B(), B(PressKind::Double)};

    depthxr::PressKindTracker tracker;
    Run run = Poll(tracker, bindings, {{0, 100}, {250, 400}}, 1200);
    ExpectDowns(run.downs[1], {{270, 420}}, "pressed twice: B double reads down from the second press to its release");
    ExpectDowns(run.downs[0], {}, "pressed twice: B does not act");

    depthxr::PressKindTracker single;
    run = Poll(single, bindings, {{0, 100}}, 1200);
    ExpectDowns(run.downs[1], {}, "pressed once: B double does not act");
    // Released at 120 ms (the poll that sees it); the window closes after 420.
    ExpectPulse(run.downs[0], 450, "pressed once: B pulses once the window has closed");

    depthxr::PressKindTracker late;
    run = Poll(late, bindings, {{0, 100}, {500, 600}}, 1500);
    ExpectDowns(run.downs[1], {}, "a second press after the window: B double does not act");
    Expect(run.downs[0].size() == 2, "a second press after the window: B acts twice: " + Show(run.downs[0]));

    // A double press held: the second press reads down for as long as it is held.
    depthxr::PressKindTracker held;
    run = Poll(held, bindings, {{0, 100}, {200, 1500}}, 2000);
    ExpectDowns(run.downs[1], {{210, 1500}}, "a held second press: B double stays down");

    // Three quick presses: a double press, then a first press.
    depthxr::PressKindTracker triple;
    run = Poll(triple, bindings, {{0, 60}, {120, 180}, {240, 300}}, 1200);
    ExpectDowns(run.downs[1], {{120, 180}}, "three presses: one double press");
    ExpectPulse(run.downs[0], 630, "three presses: the third is a normal press");
}

void TestNormalLongAndDoubleOnOneInput() {
    const std::vector<depthxr::InputBinding> bindings{B(), B(PressKind::Long), B(PressKind::Double)};

    depthxr::PressKindTracker tapped_twice;
    Run run = Poll(tapped_twice, bindings, {{0, 100}, {250, 400}}, 1200);
    Expect(run.downs[0].empty() && run.downs[1].empty() && run.downs[2].size() == 1, "tapped twice: B double only");

    depthxr::PressKindTracker held;
    run = Poll(held, bindings, {{0, 900}}, 1500);
    Expect(run.downs[0].empty() && run.downs[1].size() == 1 && run.downs[2].empty(), "held: B long only");

    depthxr::PressKindTracker tapped;
    run = Poll(tapped, bindings, {{0, 100}}, 1200);
    Expect(run.downs[0].size() == 1 && run.downs[1].empty() && run.downs[2].empty(), "tapped: B only");

    // A long press does not open a double press: the next press is a first one.
    depthxr::PressKindTracker long_then_tap;
    run = Poll(long_then_tap, bindings, {{0, 700}, {800, 900}}, 1800);
    Expect(run.downs[1].size() == 1 && run.downs[2].empty() && run.downs[0].size() == 1,
           "a long press then a tap: B long, then B, no double: " + Show(run.downs[0]) + Show(run.downs[2]));

    // Tapped, then held: a double press held, not a long one.
    depthxr::PressKindTracker tap_then_hold;
    run = Poll(tap_then_hold, bindings, {{0, 100}, {200, 1200}}, 1800);
    Expect(run.downs[2].size() == 1 && run.downs[1].empty() && run.downs[0].empty(),
           "tapped then held: B double only");
}

void TestAHoldOnAContestedBindingSeesOnlyAPulse() {
    // A Pivot profile held on B, B long bound too: holding is a long press.
    const std::vector<depthxr::InputBinding> with_long{B(), B(PressKind::Long)};
    depthxr::PressKindTracker tracker;
    Run run = Poll(tracker, with_long, {{0, 2000}}, 2500);
    ExpectDowns(run.downs[0], {}, "with B long: holding B does not hold the profile");

    // With B double only, a long hold ends as a short pulse after the window.
    const std::vector<depthxr::InputBinding> with_double{B(), B(PressKind::Double)};
    depthxr::PressKindTracker double_tracker;
    run = Poll(double_tracker, with_double, {{0, 2000}}, 2600);
    ExpectPulse(run.downs[0], 2340, "with B double: holding B reads as a pulse after the release");
}

void TestExclusivityIsPerInputAndModifiers() {
    const depthxr::InputModifier shift = Modifier(kThrottle, "button-7");
    // B, Shift+B long, and B long on another device: B has no variant.
    const std::vector<depthxr::InputBinding> bindings{
        B(),
        Device(kStick, "button-2", PressKind::Long, {shift}),
        Device(kThrottle, "button-2", PressKind::Long),
        Device(kStick, "button-3", PressKind::Double),
    };
    depthxr::PressKindTracker tracker;
    const Run run = Poll(tracker, bindings, {{100, 400}}, 900);
    ExpectDowns(run.downs[0], {{120, 420}}, "variants on other inputs or modifiers do not delay B");
}

// Modifiers and press kinds together, as PollInputBindingDown combines them:
// the latch decides whether the input acts, the tracker how it was pressed.
void TestModifiersAndPressKinds() {
    using Latch = depthxr::ModifierLatch;
    const depthxr::InputModifier shift = Modifier(kThrottle, "button-7");
    const std::vector<depthxr::InputModifier> declared{shift};
    const std::vector<depthxr::InputBinding> bindings{
        B(),
        Device(kStick, "button-2", PressKind::Normal, {shift}),
        Device(kStick, "button-2", PressKind::Long, {shift}),
    };
    const auto run = [&](const Downs& b_presses, const Downs& shift_presses, int until) {
        Latch latch;
        depthxr::PressKindTracker tracker;
        Run result;
        result.downs.resize(bindings.size());
        std::vector<bool> down(bindings.size(), false);
        for (const depthxr::InputBinding& binding : bindings) {
            tracker.Reads(binding, false, {}, At(-30));
        }
        for (int ms = 0; ms <= until; ms += 30) {
            const bool b_held = HeldAt(b_presses, ms);
            const bool shift_held = HeldAt(shift_presses, ms);
            const auto modifier_down = [&](const depthxr::InputModifier&) { return shift_held; };
            for (std::size_t index = 0; index < bindings.size(); ++index) {
                const bool acts = latch.Acts(bindings[index], b_held, declared, modifier_down, At(ms));
                const bool reads = tracker.Reads(bindings[index], acts, {}, At(ms));
                if (reads && !down[index]) {
                    result.downs[index].push_back({ms, -1});
                } else if (!reads && down[index]) {
                    result.downs[index].back().second = ms;
                }
                down[index] = reads;
            }
        }
        return result;
    };

    // B alone: no variant on B without Shift, so it acts at once.
    Run result = run({{100, 400}}, {}, 900);
    ExpectDowns(result.downs[0], {{120, 420}}, "B with Shift+B long bound: B acts at once");
    Expect(result.downs[1].empty() && result.downs[2].empty(), "B alone: no Shift+B binding acts");

    // Shift held, B held: Shift+B long.
    result = run({{100, 1000}}, {{0, 1100}}, 1500);
    Expect(result.downs[0].empty() && result.downs[1].empty(), "Shift+B held: neither B nor Shift+B acts");
    ExpectDowns(result.downs[2], {{630, 1020}}, "Shift+B held: Shift+B long acts 500 ms after the press seen at 120 ms");

    // Shift held, B tapped: Shift+B, as a pulse.
    result = run({{100, 250}}, {{0, 600}}, 900);
    Expect(result.downs[0].empty() && result.downs[2].empty(), "Shift+B tapped: neither B nor Shift+B long");
    ExpectPulse(result.downs[1], 270, "Shift+B tapped: Shift+B pulses at the release");
}

// A device held at its connection reads released until released once
// (InputConnectPriming): that hold is no press at all, and cannot be the
// first half of a double press.
void TestPrimingAtConnect() {
    const std::vector<depthxr::InputBinding> bindings{B(), B(PressKind::Double)};
    depthxr::InputConnectPriming priming;
    const std::wstring stick = L"{stick}";
    priming.DeviceConnected(stick);
    depthxr::PressKindTracker tracker;
    const Downs presses{{0, 400}, {450, 550}, {700, 800}};
    Run run;
    run.downs.resize(bindings.size());
    std::vector<bool> down(bindings.size(), false);
    for (const depthxr::InputBinding& binding : bindings) {
        tracker.Reads(binding, false, {}, At(-30));
    }
    for (int ms = 0; ms <= 1500; ms += 30) {
        const bool acts = priming.Filter(stick, "button-2", HeldAt(presses, ms));
        for (std::size_t index = 0; index < bindings.size(); ++index) {
            const bool reads = tracker.Reads(bindings[index], acts, {}, At(ms));
            if (reads && !down[index]) {
                run.downs[index].push_back({ms, -1});
            } else if (!reads && down[index]) {
                run.downs[index].back().second = ms;
            }
            down[index] = reads;
        }
    }
    ExpectDowns(run.downs[1], {{720, 810}}, "held at connect: the two presses after it make the double press");
    ExpectDowns(run.downs[0], {}, "held at connect: B does not act");
}

void TestAFeatureThatStopsPolling() {
    const std::vector<depthxr::InputBinding> bindings{B(), B(PressKind::Long)};

    // B long's feature stops polling it: B still waits, until the settings
    // change (Reset).
    depthxr::PressKindTracker tracker;
    Run run = Poll(tracker, bindings, {{3000, 3200}}, 3600, 30, {},
                   [](int ms, std::size_t index) { return index == 0 || ms < 1000; });
    ExpectPulse(run.downs[0], 3210, "B long no longer polled: B still waits for the release");
    tracker.Reset();
    Expect(tracker.Idle(), "reset: no long or double binding known");
    run = Poll(tracker, {B()}, {{100, 400}}, 900);
    ExpectDowns(run.downs[0], {{120, 420}}, "settings changed without B long: B acts at once");

    // A press under way at the very first poll, before B long was ever read,
    // reaches B first: it stays a normal press to its end, held or not, and
    // B long does not take it too.
    for (const int release : {200, 1200}) {
        depthxr::PressKindTracker first;
        Run run;
        run.downs.resize(2);
        std::vector<bool> down(2, false);
        for (int ms = 0; ms <= 1800; ms += 30) {
            const bool acts = ms < release;
            const bool reads[2] = {first.Reads(B(), acts, {}, At(ms)), first.Reads(B(PressKind::Long), acts, {}, At(ms))};
            for (std::size_t index = 0; index < 2; ++index) {
                if (reads[index] && !down[index]) {
                    run.downs[index].push_back({ms, -1});
                } else if (!reads[index] && down[index]) {
                    run.downs[index].back().second = ms;
                }
                down[index] = reads[index];
            }
        }
        const int released = (release + 29) / 30 * 30;
        ExpectDowns(run.downs[0], {{0, released}}, "a press at the very first poll: B reads it once, as it is");
        ExpectDowns(run.downs[1], {}, "a press at the very first poll: B long does not take it");
    }

    // Nobody polls while B is held, then polling resumes with B still held:
    // that is a new press, timed from the resumption.
    depthxr::PressKindTracker resumed;
    run = Poll(resumed, bindings, {{0, 3000}}, 3500, 30, {},
               [](int ms, std::size_t) { return ms < 300 || ms >= 2000; });
    ExpectDowns(run.downs[1], {{2520, 3000}}, "polling resumed under a hold: B long times it from then");
    ExpectDowns(run.downs[0], {}, "polling resumed under a hold: B does not act");

    // B long's feature still polling, B's paused from its release (at 120 ms,
    // where its pulse starts) to 300 ms: the pulse waits to be read once,
    // then ends at the next poll, kPulse being over.
    depthxr::PressKindTracker paused;
    run = Poll(paused, bindings, {{0, 100}}, 1200, 30, {},
               [](int ms, std::size_t index) { return index == 1 || ms < 120 || ms >= 300; });
    ExpectDowns(run.downs[0], {{300, 330}}, "B polled again: its pulse is read once");
}

void TestSlowPollsStillSeeThePulse() {
    // Frames 150 ms apart: the pulse still reads down once.
    const std::vector<depthxr::InputBinding> bindings{B(), B(PressKind::Long)};
    depthxr::PressKindTracker tracker;
    const Run run = Poll(tracker, bindings, {{0, 200}}, 1200, 150);
    ExpectDowns(run.downs[0], {{300, 450}}, "polled every 150 ms: B reads down once");
}

void TestTimingsComeFromTheSettings() {
    const std::vector<depthxr::InputBinding> bindings{B(), B(PressKind::Long), B(PressKind::Double)};
    const depthxr::PressTimings slow{std::chrono::milliseconds(800), std::chrono::milliseconds(500)};
    depthxr::PressKindTracker tracker;
    Run run = Poll(tracker, bindings, {{0, 700}}, 2000, 30, slow);
    Expect(run.downs[1].empty() && run.downs[0].size() == 1, "long press at 800 ms: held 700 ms is a normal press");

    depthxr::PressKindTracker window;
    run = Poll(window, bindings, {{0, 100}, {500, 600}}, 2000, 30, slow);
    Expect(run.downs[2].size() == 1 && run.downs[0].empty(), "double-press window of 500 ms: 400 ms apart is a double press");
}

std::string Config(const std::string& core_extra, const std::string& turbo_bindings) {
    return R"({"version":3,"core":{"enabled":true,"logLevel":"info")" + core_extra +
           R"(},"applications":[],"modules":{"depthxr":{"enabled":false,"defaults":{"stereoBoost":1,"convergence":0},)"
           R"("bindings":{"toggleEnabled":{"type":"none"}},"profiles":[]},"pivotxr":{"enabled":false,"defaults":{},"profiles":[]},)"
           R"("turbo":{"enabled":true,"toggleBindings":)" + turbo_bindings + "}}}";
}

void TestConfigPressKinds() {
    const std::string bindings = std::string(R"([{"type":"device","deviceGuid":")") + kStick +
        R"(","inputPath":"button-2"},{"type":"device","deviceGuid":")" + kStick +
        R"(","inputPath":"button-2","pressKind":"long"},{"type":"keyboard","chord":["F8"],"pressKind":"double"},)"
        R"({"type":"keyboard","chord":["F9"],"pressKind":"normal"}])";
    const depthxr::ParseResult parsed = depthxr::ParseConfig(Config("", bindings));
    Expect(parsed.ok, "config with press kinds parses: " + parsed.error);
    if (!parsed.ok) {
        return;
    }
    const auto& toggles = parsed.document.turbo.toggle_bindings;
    Expect(toggles.size() == 4 && toggles[0].press_kind == PressKind::Normal && toggles[1].press_kind == PressKind::Long &&
               toggles[2].press_kind == PressKind::Double && toggles[3].press_kind == PressKind::Normal,
           "press kinds parsed, absent as normal");
    Expect(parsed.document.core.long_press_ms == 500 && parsed.document.core.double_press_ms == 300,
           "the durations default to 500 and 300 ms");

    const depthxr::ResolvedRuntimeConfig resolved = depthxr::ResolveRuntimeConfig(parsed.document, "DCS.exe");
    Expect(resolved.turbo.toggle_bindings.size() == 4 && resolved.turbo.toggle_bindings[1].press_kind == PressKind::Long,
           "press kinds resolved");

    const depthxr::ParseResult bad = depthxr::ParseConfig(Config("", R"([{"type":"keyboard","chord":["F8"],"pressKind":"triple"}])"));
    Expect(!bad.ok, "an unknown press kind is refused");
    const depthxr::ParseResult not_string = depthxr::ParseConfig(Config("", R"([{"type":"keyboard","chord":["F8"],"pressKind":2}])"));
    Expect(!not_string.ok, "a press kind must be a string");
}

void TestConfigDurations() {
    depthxr::ParseResult parsed = depthxr::ParseConfig(Config(R"(,"longPressMs":700,"doublePressMs":250)", "[]"));
    Expect(parsed.ok && parsed.document.core.long_press_ms == 700 && parsed.document.core.double_press_ms == 250,
           "core.longPressMs and core.doublePressMs parsed: " + parsed.error);
    const depthxr::ResolvedRuntimeConfig resolved = depthxr::ResolveRuntimeConfig(parsed.document, "DCS.exe");
    Expect(resolved.core.long_press_ms == 700 && resolved.core.double_press_ms == 250, "durations resolved");

    parsed = depthxr::ParseConfig(Config(R"(,"longPressMs":10,"doublePressMs":99999)", "[]"));
    Expect(parsed.ok && parsed.document.core.long_press_ms == 200 && parsed.document.core.double_press_ms == 1000,
           "durations clamped to 200-2000 and 100-1000 ms");
}

} // namespace

int main() {
    TestANormalBindingAloneReadsAsItsInput();
    TestLongPress();
    TestALongBindingAlone();
    TestDoublePress();
    TestNormalLongAndDoubleOnOneInput();
    TestAHoldOnAContestedBindingSeesOnlyAPulse();
    TestExclusivityIsPerInputAndModifiers();
    TestModifiersAndPressKinds();
    TestPrimingAtConnect();
    TestAFeatureThatStopsPolling();
    TestSlowPollsStillSeeThePulse();
    TestTimingsComeFromTheSettings();
    TestConfigPressKinds();
    TestConfigDurations();
    if (g_failures != 0) {
        std::cerr << g_failures << " failure(s)\n";
        return EXIT_FAILURE;
    }
    std::cout << "input press kind tests passed\n";
    return EXIT_SUCCESS;
}
