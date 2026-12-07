#include "depthxr/input_press_kinds.h"

#include "depthxr/input_modifiers.h"

namespace depthxr {

bool PressKindTracker::Reads(const InputBinding& binding, bool acts, const PressTimings& timings, Clock::time_point now) {
    std::string key = BindingInputKey(binding);
    bool first_variant = false;
    if (binding.press_kind != PressKind::Normal) {
        const auto [entry, inserted] = variants_.try_emplace(key);
        first_variant = inserted;
        (binding.press_kind == PressKind::Long ? entry->second.has_long : entry->second.has_double) = true;
    }

    const auto variants = variants_.find(key);
    const bool has_long = variants != variants_.end() && variants->second.has_long;
    const bool has_double = variants != variants_.end() && variants->second.has_double;

    auto found = inputs_.find(key);
    if (binding.press_kind == PressKind::Normal && !has_long && !has_double) {
        // No long or double binding on this input: it reads as it is, at once.
        return acts;
    }
    if (found == inputs_.end()) {
        Prune(now);
        Input fresh;
        if (first_variant && acts) {
            // The input's first long or double binding, learned during a
            // press: the normal binding may already have read that press as
            // it is, so the press stays a normal one to its end, and the new
            // binding does not take it too.
            fresh.down = true;
            fresh.press_start = now;
            fresh.last_read = now;
        }
        found = inputs_.emplace(std::move(key), fresh).first;
    }

    Input& input = found->second;
    Update(input, acts, has_long, has_double, timings, now);
    switch (binding.press_kind) {
    case PressKind::Long:
        if (input.down && input.had_long && !input.second && now - input.press_start >= timings.long_press) {
            input.long_read = true;
            return true;
        }
        return false;
    case PressKind::Double:
        return input.down && input.second;
    case PressKind::Normal:
        break;
    }
    return input.Contested() ? ReadPulse(input, now) : input.down;
}

void PressKindTracker::Update(Input& input,
                              bool acts,
                              bool has_long,
                              bool has_double,
                              const PressTimings& timings,
                              Clock::time_point now) {
    if (now - input.last_read > kStaleRead) {
        // Nothing read this input for a while (or ever): what it remembers
        // may have ended unseen. A press held now is a new press.
        input = Input{};
    }
    input.last_read = now;

    // The double-press window closed with no second press: the first press
    // was the normal binding's.
    if (!input.down && now - input.release > timings.double_press) {
        if (input.normal_pending) {
            input.normal_pending = false;
            input.pulse_start = now;
            input.pulse_seen = false;
        }
        input.can_double = false;
    }

    if (acts && !input.down) {
        input.down = true;
        input.press_start = now;
        input.had_long = has_long;
        input.had_double = has_double;
        input.second = has_double && input.can_double;
        input.can_double = false;
        input.long_read = false;
        if (input.second) {
            // The first press was half of this double press, not a normal one.
            input.normal_pending = false;
        }
        return;
    }
    if (!acts && input.down) {
        input.down = false;
        input.release = now;
        if (input.second || !input.Contested()) {
            return;
        }
        if (input.long_read) {
            // It was a long press: the long binding read it. Released past
            // the threshold before the long binding read it down, it is still
            // the normal binding's: one of them acts.
            return;
        }
        if (input.had_double) {
            input.normal_pending = true;
            input.can_double = true;
        } else {
            input.pulse_start = now;
            input.pulse_seen = false;
        }
    }
}

bool PressKindTracker::ReadPulse(Input& input, Clock::time_point now) {
    if (!input.pulse_start.has_value()) {
        return false;
    }
    // Down at least once, and for kPulse: a feature polling late (a slow
    // frame) still sees the press.
    if (input.pulse_seen && now - *input.pulse_start >= kPulse) {
        input.pulse_start.reset();
        return false;
    }
    input.pulse_seen = true;
    return true;
}

void PressKindTracker::Prune(Clock::time_point now) {
    // Inputs no longer read (their features turned off) would otherwise stay.
    if (inputs_.size() >= 64) {
        std::erase_if(inputs_, [&](const auto& entry) { return now - entry.second.last_read > kStaleRead; });
    }
}

} // namespace depthxr
