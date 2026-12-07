#pragma once

#include "depthxr/settings.h"

#include <chrono>
#include <optional>
#include <string>
#include <unordered_map>

namespace depthxr {

// Long and double presses. A binding's press kind (InputBinding::press_kind)
// is part of its identity, like its modifiers: B, B long and Shift+B double
// are three bindings on two inputs (an input here being a button or a chord
// with the modifiers a binding requires, BindingInputKey).
//
// What a feature reads, wherever a binding is read
// (OpenXrLayer::PollInputBindingDown), so every feature gets the same rules:
// - a long binding reads down from long_press of holding until the release;
// - a double binding reads down from its second press, started within
//   double_press of the first one's release, until that second release;
// - a normal binding on an input that also has a long or double binding
//   waits to know which press it was: it fires when released before the
//   long-press threshold, or once the double-press window has closed with no
//   second press, and then reads down for a short pulse (kPulse), long enough
//   for each feature, polling every 30 ms, to see one press;
// - a normal binding on an input without such a binding reads as its input
//   does, at once.
// A hold (a Pivot profile held, say) on a contested normal binding therefore
// sees only that pulse: the app warns about it.
//
// The long and double bindings an input has are learned as they are read,
// and kept until the settings change (Reset): a binding of another game's
// profile, never read, does not delay the normal binding. Read in any order
// within a poll, as features read them, a press already under way when an
// input's first long or double binding is learned (at the very first poll)
// may already have reached a normal binding: that press stays a normal one to
// its end.
struct PressTimings {
    std::chrono::milliseconds long_press{500};
    std::chrono::milliseconds double_press{300};
};

class PressKindTracker {
public:
    using Clock = std::chrono::steady_clock;
    // How long a contested normal binding reads down once decided.
    static constexpr Clock::duration kPulse = std::chrono::milliseconds(100);
    // An input not read for this long (no feature polled any of its
    // bindings) starts over: the press it remembers may have ended unseen.
    // Features poll every 30 ms; as ModifierLatch::kStalePress.
    static constexpr Clock::duration kStaleRead = std::chrono::milliseconds(250);

    // Whether `binding` reads down, its input acting (`acts`: held, with the
    // modifiers it requires, as ModifierLatch decides).
    bool Reads(const InputBinding& binding, bool acts, const PressTimings& timings, Clock::time_point now = Clock::now());

    // No long or double binding read yet: normal bindings read as their inputs.
    bool Idle() const { return variants_.empty(); }

    // Forgets every binding and press: the settings changed.
    void Reset() {
        variants_.clear();
        inputs_.clear();
    }

private:
    // The long and double bindings an input has.
    struct Variants {
        bool has_long{false};
        bool has_double{false};
    };
    // One input's presses.
    struct Input {
        Clock::time_point last_read;
        bool down{false};
        Clock::time_point press_start;
        Clock::time_point release;
        // Taken at the press: whether the input had a long or a double
        // binding, so the press reads to its end by the rules it began with.
        bool had_long{false};
        bool had_double{false};
        // The press under way (or the last one) is a double press's second.
        bool second{false};
        // The long binding read the press under way down: a long press.
        bool long_read{false};
        // The last press was short and a first one: a press within the
        // double-press window after its release is a second press.
        bool can_double{false};
        // A contested normal binding waits on the double-press window.
        bool normal_pending{false};
        // The normal binding's pulse, and whether it has read down once.
        std::optional<Clock::time_point> pulse_start;
        bool pulse_seen{false};

        bool Contested() const { return had_long || had_double; }
    };

    void Update(Input& input, bool acts, bool has_long, bool has_double, const PressTimings& timings, Clock::time_point now);
    static bool ReadPulse(Input& input, Clock::time_point now);
    void Prune(Clock::time_point now);

    std::unordered_map<std::string, Variants> variants_;
    std::unordered_map<std::string, Input> inputs_;
};

} // namespace depthxr
