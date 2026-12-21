#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>

namespace depthxr {

// Sustained first-use age safety guard.
//
// Counts successful FIRST contributions of newly rendered game images, once per
// source (a 90 Hz stream of repeats is never mistaken for 90 Hz of fresh
// input). Age starts at wait grant and ends at entry to runtime submission.
//
// When a workload physically cannot stay within the freshness budget across two
// consecutive 1 s windows, Frame Generation stands down cleanly to native
// passthrough and tries again: as soon as the game runs well above the pace it
// was overloaded at, or, at that pace or a little better, after a wait that
// doubles with each try that does not last. Passing frames through gives a
// GPU-bound game back only what generating cost it (about 12% at 25 fps,
// 2026-12-20), so asking for more than that alone would keep a steady heavy
// scene in standby for good.
class FrameGenSourceBudget {
  public:
    using Clock = std::chrono::steady_clock;
    using Time = Clock::time_point;
    using Duration = Clock::duration;
    using Ms = std::chrono::milliseconds;

    static constexpr Ms kDefaultLimit{120};
    static constexpr Ms kInitialHold{1000};
    static constexpr Ms kMaxHold{30000};
    // The timed try: Dynamic's waits after a stand-down.
    static constexpr Ms kInitialRetry{10000};
    static constexpr Ms kMaxRetry{160000};
    // Generating this long without another trip starts both waits over.
    static constexpr Ms kLasted{30000};
    static constexpr Ms kSettle{2000};
    static constexpr Ms kObserveWindow{1000};
    static constexpr Ms kRecoverWindow{500};

    void Configure(Ms limit) {
        *this = {};
        limit_ = limit;
    }
    bool Enabled() const { return limit_ > Ms::zero(); }
    bool Held() const { return held_; }
    Ms Limit() const { return limit_; }
    // The last release was a timed try, not the game running faster.
    bool TimedRetry() const { return timed_retry_; }

    void Start(Time now) {
        if (held_) return;
        settle_until_ = now + kSettle;
        newest_ = 0;
        restart_ = now;
        Reset();
    }

    bool Observe(std::uint64_t source, Time grant, Time now) { return Observe(source, grant, now, limit_); }

    bool Observe(std::uint64_t source, Time grant, Time now, Ms effective_limit) {
        if (!Enabled() || held_ || !source || source <= newest_ || grant == Time{} || now < grant) return false;
        const Ms active_limit = effective_limit > Ms::zero() ? effective_limit : limit_;
        newest_ = source;
        if (now < settle_until_) return false;
        if (!Advance(now)) return false;
        over_ += (now - grant > active_limit) ? 1u : 0u;
        if (now - start_ < kObserveWindow) return false;
        const auto interval = (now - start_) / samples_;
        // Require at least 6 sources in the 1 s window (handles 6-90 fps) and
        // >20% exceeding the freshness budget.
        const bool sustained = samples_ >= 6 && over_ * 5 > samples_;
        if (!Finish(now, sustained)) return false;
        held_ = true;
        // Recovery requires sustained healthy passthrough frames noticeably
        // faster than the overloaded pace and comfortably within budget.
        recover_at_ = std::min(Duration(active_limit) / 3, interval * 85 / 100);
        overloaded_at_ = interval;
        if (restart_ != Time{} && now - restart_ >= kLasted) {
            hold_ = kInitialHold;
            retry_ = kInitialRetry;
        }
        until_ = now + hold_;
        hold_ = std::min(hold_ * 2, kMaxHold);
        retry_at_ = now + retry_;
        retry_ = std::min(retry_ * 2, kMaxRetry);
        Reset();
        return true;
    }

    bool Passthrough(Time now, bool healthy) {
        if (!held_) return false;
        if (!healthy) {
            Reset();
            return false;
        }
        if (!Advance(now) || now - start_ < kRecoverWindow) return false;
        const bool recovered = samples_ >= 6 && (now - start_) <= recover_at_ * samples_;
        // No slower than it was overloaded at: slower, a try is bound to fail.
        const bool retry = samples_ >= 6 && now >= retry_at_ && (now - start_) <= overloaded_at_ * samples_;
        if (!Finish(now, recovered || retry) || now < until_) return false;
        timed_retry_ = !recovered;
        held_ = false;
        Start(now);
        return true;
    }

  private:
    void Reset() {
        start_ = previous_ = {};
        samples_ = over_ = 0;
        prior_ = false;
    }
    bool Advance(Time now) {
        if (previous_ == Time{} || now <= previous_ || now - previous_ > Ms(300)) {
            Reset();
            previous_ = start_ = now;
            return false;
        }
        ++samples_;
        previous_ = now;
        return true;
    }
    bool Finish(Time now, bool qualifies) {
        const bool enough = qualifies && prior_;
        prior_ = qualifies;
        start_ = now;
        samples_ = over_ = 0;
        return enough;
    }

    Ms limit_{kDefaultLimit};
    Ms hold_{kInitialHold};
    Ms retry_{kInitialRetry};
    Time start_{}, previous_{}, settle_until_{}, until_{}, retry_at_{}, restart_{};
    Duration recover_at_{}, overloaded_at_{};
    std::uint64_t newest_{};
    unsigned samples_{}, over_{};
    bool held_{}, prior_{}, timed_retry_{};
};

} // namespace depthxr
