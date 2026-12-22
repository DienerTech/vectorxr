// Replays a Turbo flight recorder trace through the real frame-call paths of
// the layer, against a runtime scripted from the same trace.
//
//   depthxr_turbo_replay_tests                      the self tests
//   depthxr_turbo_replay_tests --replay <file>...   replay a recorded trace
//
// A replay issues the application's recorded xrWaitFrame, xrBeginFrame and
// xrEndFrame calls on as many threads as made them, in their recorded order,
// each as long after its thread's previous call returned as it was recorded
// to be, and not before the calls of other threads that had returned before
// it in the recording. The scripted runtime answers each of its calls with the recorded
// duration, prediction and result, in the order the layer makes them. The
// replay is judged by what must hold whatever the timing, not by equality
// with the recording (turbo_replay.h, Judge).
//
// It creates no graphics device, and it runs in real time: the layer reads
// the steady clock directly.

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <mutex>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include <Windows.h>
#include <d3d11.h>
#include <openxr/openxr_platform.h>

#include "depthxr/openxr_layer.h"
#include "depthxr/turbo_probe_guard.h"
#include "depthxr/turbo_trace.h"

#include "turbo_replay.h"

using namespace std::chrono_literals;

namespace depthxr {

// Test-only access to the layer's frame-pacing state. Prepare, Cleanup and
// the recorder calls are the parts of turbo_frame_tests.cpp's peer of the
// same name that a replay needs, copied here so that file stays as it is.
class TurboFrameTestPeer {
  public:
    static OpenXrLayer& Layer() { return OpenXrLayer::Instance(); }

    // Turbo engaged mid-flight in `mode`: a frame begun, a steady cadence.
    static void Prepare(TurboPacingMode mode, PFN_xrWaitFrame wait_frame, PFN_xrBeginFrame begin_frame,
                        PFN_xrEndFrame end_frame) {
        OpenXrLayer& layer = Layer();
        layer.StopTurboAsyncWorker();
        layer.ResetTurboFrameState();
        layer.turbo_probe_guard_.Configure({});
        layer.turbo_fallback_early_ = false;
        layer.turbo_reprobe_of_.reset();
        {
            std::scoped_lock lock(layer.mutex_);
            layer.resolved_settings_ = {};
            layer.resolved_settings_.core.enabled = true;
            layer.resolved_settings_.turbo.enabled = true;
            layer.resolved_settings_.turbo.metrics_mode = TurboMetricsMode::kOff;
            layer.resolved_settings_.turbo.pacing_mode =
                mode == TurboPacingMode::kSequenced ? TurboPacingSetting::kSequenced : TurboPacingSetting::kAsync;
            layer.current_exe_name_ = "turbo-replay-tests.exe";
            layer.runtime_name_ = "Scripted OpenXR Runtime";
            layer.runtime_version_ = "test";
            layer.active_session_ = XR_NULL_HANDLE;
            layer.quadviews_session_active_ = false;
            layer.varjo_compatible_quadviews_active_ = false;
            layer.quad_views_extension_requested_ = false;
            layer.varjo_foveated_rendering_extension_requested_ = false;
            layer.turbo_toggle_enabled_ = true;
            layer.turbo_runtime_error_streak_.store(0);
            layer.turbo_effective_active_.store(false);
            layer.turbo_recovery_blocked_.store(false);
            layer.ConfigureTurboRecoveryLocked({}, {});
            layer.turbo_binding_last_poll_time_ = std::chrono::steady_clock::now();
            layer.turbo_binding_down_cached_ = false;
            layer.turbo_pacing_mode_ = mode;
            layer.turbo_pacing_source_ = OpenXrLayer::TurboPacingSource::kForced;
            layer.turbo_pacing_resolved_ = true;
            layer.turbo_pacing_verdict_pending_ = false;
            layer.turbo_cadence_healthy_streak_ = 90;
            layer.turbo_cadence_ready_ = true;
            layer.session_begin_wall_time_ = std::chrono::steady_clock::now() - 10s;
            layer.pacing_last_end_time_.reset();
            layer.app_submitting_layers_.reset();
            layer.next_wait_frame_ = wait_frame;
            layer.next_begin_frame_ = begin_frame;
            layer.next_end_frame_ = end_frame;
            layer.frame_pacing_debug_enabled_.store(false, std::memory_order_relaxed);
        }
        {
            std::scoped_lock lock(layer.turbo_mutex_);
            layer.turbo_last_predicted_display_time_ = 10'000'000'000;
            layer.turbo_last_predicted_display_period_ = 11'111'111;
            layer.turbo_last_should_render_ = true;
            layer.turbo_max_returned_display_time_ = 10'000'000'000;
            layer.turbo_frame_begun_ = true;
            layer.turbo_valve_open_ = true;
        }
        layer.turbo_frame_interception_required_.store(true, std::memory_order_release);
    }

    // Turbo disabled in settings: every frame call goes straight to the runtime.
    static void DisableTurbo() {
        auto& layer = Layer();
        {
            std::scoped_lock lock(layer.mutex_);
            layer.resolved_settings_.turbo.enabled = false;
        }
        layer.turbo_frame_interception_required_.store(false, std::memory_order_release);
    }

    // The runtime's timing as the layer last saw it, before the replay's first wait.
    static void SeedPrediction(XrTime time, XrDuration period) {
        auto& layer = Layer();
        std::scoped_lock lock(layer.turbo_mutex_);
        layer.turbo_last_predicted_display_time_ = time;
        layer.turbo_last_predicted_display_period_ = period;
        layer.turbo_max_returned_display_time_ = time;
    }

    static XrResult ForwardEndFrame(XrSession session, const XrFrameEndInfo* frame_end_info) {
        OpenXrLayer& layer = Layer();
        std::unique_lock lock(layer.mutex_);
        return layer.ForwardEndFrame(session, frame_end_info, lock);
    }

    static std::filesystem::path StartRecorder(const std::filesystem::path& path) {
        auto& layer = Layer();
        layer.logger_.Initialize(path);
        layer.logger_.SetLevel(LogLevel::Debug);
        layer.turbo_trace_.Start(layer.logger_);
        return layer.logger_.ActiveLogPath();
    }

    static void EndRecorder() {
        Layer().turbo_trace_.Stop();
        Layer().logger_.SetLevel(LogLevel::Info);
    }

    // Closes the log file, so the folder holding it can be removed.
    static void ReleaseLog(const std::filesystem::path& log) { Layer().logger_.Initialize(log); }

    static void Cleanup() {
        OpenXrLayer& layer = Layer();
        layer.StopTurboAsyncWorker();
        layer.ResetTurboFrameState();
    }
};

// The recorder's writer is woken once half its queue waits (the part of
// turbo_trace_tests.cpp's peer the rotation test needs).
class TurboTraceTestPeer {
  public:
    static bool QueueHalfFull(TurboTimingTrace& trace) {
        std::scoped_lock lock(trace.mutex_);
        return trace.count_ >= TurboTimingTrace::kCapacity / 2;
    }
};

} // namespace depthxr

namespace {

using namespace depthxr::turbo_replay;
using Clock = std::chrono::steady_clock;

// --- Time ----------------------------------------------------------------------

// A thread's sleep to a point on the steady clock. An ordinary Windows sleep
// wakes on the 15.6 ms timer tick, longer than a frame: a high-resolution
// timer where the system has one, and the last stretch yielded away.
void SleepUntil(Clock::time_point until) {
    thread_local const HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, 0x00000002 /* high resolution */,
                                                             TIMER_ALL_ACCESS);
    for (;;) {
        const auto left = until - Clock::now();
        if (left <= 0ns) return;
        if (left > 300us && timer) {
            LARGE_INTEGER due;
            due.QuadPart = -std::chrono::duration_cast<std::chrono::nanoseconds>(left - 200us).count() / 100;
            if (SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) {
                WaitForSingleObject(timer, INFINITE);
                continue;
            }
        } else if (left > 20ms) {
            std::this_thread::sleep_for(left - 17ms);
            continue;
        }
        std::this_thread::yield();
    }
}

// The same, given up when `stop` is set: looked at every 20 ms.
void SleepUntil(Clock::time_point until, const std::atomic<bool>& stop) {
    while (!stop.load(std::memory_order_relaxed)) {
        const auto now = Clock::now();
        if (now >= until) return;
        SleepUntil(std::min(until, now + 20ms));
    }
}

// --- The scripted runtime --------------------------------------------------------

// Answers the layer's frame calls from a plan: each call of a kind takes the
// next recorded duration, and a recorded failure fails the call it lands on
// with no change of frame state. Otherwise it keeps the frame-call rules the
// layer depends on, which turbo_frame_tests.cpp's FakeRuntime also models
// (those rules are restated here, not shared with it):
// - xrBeginFrame needs a completed xrWaitFrame (XR_ERROR_CALL_ORDER_INVALID
//   otherwise, no state change) and returns XR_FRAME_DISCARDED when a frame is
//   already begun. An interlocked runtime accepts it before the wait completes.
// - xrWaitFrame is held while a waited frame is still unbegun, until its
//   begin. A wait no begin lets go within kHeldWait fails instead of hanging.
// - On an interlocked runtime, a wait from another thread than the submitting
//   one completes only after a later xrEndFrame.
// - xrEndFrame needs a begun frame.
// Past the end of the script, calls take the last recorded duration and waits
// keep adding the last period.
class ScriptedRuntime {
  public:
    static constexpr auto kHeldWait = 3s;

    ScriptedRuntime(const Plan& plan, double speed) : plan_(plan), speed_(speed), frame_thread_(std::this_thread::get_id()) {
        if (active_) throw std::runtime_error("Only one scripted runtime may be active at a time");
        tokens_ = plan.initial_wait_token ? 1 : 0;
        if (!plan.waits.empty()) {
            last_time_ = plan.waits.front().display_time - plan.waits.front().period;
            last_period_ = plan.waits.front().period;
        }
        active_ = this;
    }
    ~ScriptedRuntime() {
        ReleaseAll();
        active_ = nullptr;
    }
    ScriptedRuntime(const ScriptedRuntime&) = delete;
    ScriptedRuntime& operator=(const ScriptedRuntime&) = delete;

    static XrResult XRAPI_CALL WaitFrame(XrSession, const XrFrameWaitInfo*, XrFrameState* state) {
        ScriptedRuntime& runtime = *active_;
        std::unique_lock lock(runtime.mutex_);
        const std::size_t index = runtime.seen_.runtime_calls[0]++;
        runtime.calls_ += 'W';
        const bool scripted = index < runtime.plan_.waits.size();
        ScriptedWait answer = scripted ? runtime.plan_.waits[index] : ScriptedWait{};
        if (!scripted) answer.duration_ns = runtime.plan_.waits.empty() ? 0 : runtime.plan_.waits.back().duration_ns;
        ++runtime.active_waits_;
        runtime.seen_.max_concurrent_waits = std::max<std::uint64_t>(runtime.seen_.max_concurrent_waits,
                                                                     runtime.active_waits_);
        const bool behind_unbegun = runtime.tokens_ > 0;
        if (behind_unbegun) ++runtime.seen_.waits_behind_unbegun;
        const bool interlocked = runtime.plan_.interlocked && std::this_thread::get_id() != runtime.frame_thread_;
        const std::uint64_t end_mark = runtime.seen_.runtime_calls[2];
        lock.unlock();
        runtime.Take(answer.duration_ns);
        lock.lock();
        const bool let_go = runtime.cv_.wait_for(lock, kHeldWait, [&] {
            return runtime.release_all_ ||
                   (runtime.tokens_ == 0 && (!interlocked || runtime.seen_.runtime_calls[2] > end_mark));
        });
        --runtime.active_waits_;
        if (!let_go) {
            ++runtime.seen_.waits_never_released;
            return XR_ERROR_RUNTIME_FAILURE;
        }
        if (answer.result < 0) return static_cast<XrResult>(answer.result);
        if (!scripted) {
            answer.period = runtime.last_period_;
            answer.display_time = runtime.last_time_ + runtime.last_period_;
        }
        runtime.last_time_ = answer.display_time;
        runtime.last_period_ = answer.period;
        ++runtime.tokens_;
        state->predictedDisplayTime = answer.display_time;
        state->predictedDisplayPeriod = answer.period;
        state->shouldRender = answer.should_render ? XR_TRUE : XR_FALSE;
        return static_cast<XrResult>(answer.result);
    }

    static XrResult XRAPI_CALL BeginFrame(XrSession, const XrFrameBeginInfo*) {
        ScriptedRuntime& runtime = *active_;
        std::unique_lock lock(runtime.mutex_);
        const std::size_t index = runtime.seen_.runtime_calls[1]++;
        runtime.calls_ += 'B';
        const ScriptedCall answer = Answer(runtime.plan_.begins, index);
        XrResult result = static_cast<XrResult>(answer.result);
        if (answer.result >= 0) {
            if (runtime.tokens_ == 0 && !runtime.plan_.interlocked) {
                ++runtime.seen_.begins_without_wait;
                result = XR_ERROR_CALL_ORDER_INVALID;
            } else {
                result = runtime.frame_open_ ? XR_FRAME_DISCARDED : XR_SUCCESS;
                if (runtime.frame_open_) ++runtime.seen_.discarded_begins;
                if (runtime.tokens_ > 0) --runtime.tokens_;
                runtime.frame_open_ = true;
                runtime.previous_begun_ = runtime.current_begun_;
                runtime.current_begun_ = runtime.last_time_;
                runtime.cv_.notify_all();
            }
        }
        lock.unlock();
        runtime.Take(answer.duration_ns);
        return result;
    }

    static XrResult XRAPI_CALL EndFrame(XrSession, const XrFrameEndInfo* info) {
        ScriptedRuntime& runtime = *active_;
        std::unique_lock lock(runtime.mutex_);
        const std::size_t index = runtime.seen_.runtime_calls[2]++;
        runtime.calls_ += 'E';
        runtime.frame_thread_ = std::this_thread::get_id();
        const ScriptedCall answer = Answer(runtime.plan_.ends, index);
        XrResult result = static_cast<XrResult>(answer.result);
        ++runtime.active_ends_;
        runtime.seen_.max_concurrent_ends = std::max<std::uint64_t>(runtime.seen_.max_concurrent_ends,
                                                                    runtime.active_ends_);
        if (answer.result >= 0) {
            if (!runtime.frame_open_) {
                ++runtime.seen_.ends_without_begin;
                result = XR_ERROR_CALL_ORDER_INVALID;
            } else {
                if (info->displayTime < runtime.previous_begun_) ++runtime.seen_.stale_ends;
                runtime.frame_open_ = false;
            }
        }
        runtime.cv_.notify_all();
        lock.unlock();
        runtime.Take(answer.duration_ns);
        lock.lock();
        --runtime.active_ends_;
        return result;
    }

    void ReleaseAll() {
        {
            std::scoped_lock lock(mutex_);
            release_all_ = true;
        }
        released_.store(true);
        cv_.notify_all();
    }

    // The scripted runtime's own observations (the rest of Observed is the replay's).
    Observed Seen() const {
        std::scoped_lock lock(mutex_);
        return seen_;
    }
    // The calls in the order they arrived: W, B and E.
    std::string Calls() const {
        std::scoped_lock lock(mutex_);
        return calls_;
    }

  private:
    static ScriptedCall Answer(const std::vector<ScriptedCall>& script, std::size_t index) {
        if (index < script.size()) return script[index];
        return {0, script.empty() ? 0 : script.back().duration_ns, 0};
    }
    void Take(std::int64_t recorded_ns) const {
        if (recorded_ns <= 0) return;
        SleepUntil(Clock::now() + std::chrono::nanoseconds(static_cast<std::int64_t>(recorded_ns / speed_)),
                   released_);
    }

    inline static ScriptedRuntime* active_{nullptr};
    const Plan& plan_;
    const double speed_;
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::atomic<bool> released_{false};
    bool release_all_{false};
    std::thread::id frame_thread_;
    Observed seen_;
    std::string calls_;
    // A frame is begun when the replay starts (BuildPlan).
    bool frame_open_{true};
    int tokens_{0}; // waited frames not begun yet
    int active_waits_{0}, active_ends_{0};
    std::int64_t last_time_{20'000'000'000}, last_period_{11'111'111};
    std::int64_t previous_begun_{0}, current_begun_{0};
};

// --- The replay ------------------------------------------------------------------

struct ReplayOptions {
    std::optional<Mode> mode;      // instead of the recording's
    double speed{1.0};             // 2 plays twice as fast; the layer's own time bounds do not scale
    std::filesystem::path keep_in; // keep the replay's log and recorder files here
};

struct ReplayResult {
    Mode mode{Mode::kPassThrough};
    Observed seen;
    std::string runtime_calls;
    std::vector<std::filesystem::path> recorder_files; // only with keep_in
    std::optional<Recording> replayed; // what the replay's own recorder shows
    double seconds{0};
    double late_mean_ms{0}, late_max_ms{0}; // how far behind its schedule a call was issued
    double inside_ms[3]{};                  // time the application spent inside its waits, begins and ends
    // Application threads are still inside the layer and cannot be joined:
    // the process has to exit without returning from main.
    bool threads_abandoned{false};
};

XrSession ReplaySession() { return reinterpret_cast<XrSession>(static_cast<std::uintptr_t>(0x1234)); }

int g_replays = 0;

ReplayResult RunReplay(const Plan& plan, const ReplayOptions& options = {}) {
    using depthxr::TurboFrameTestPeer;
    ReplayResult result;
    result.mode = options.mode.value_or(plan.mode);
    const auto scaled = [speed = options.speed](std::int64_t ns) {
        return std::chrono::nanoseconds(static_cast<std::int64_t>(ns / speed));
    };

    const bool keep = !options.keep_in.empty();
    const std::filesystem::path directory = keep ? options.keep_in :
        std::filesystem::temp_directory_path() /
            ("vxr-replay-" + std::to_string(GetCurrentProcessId()) + "-" + std::to_string(++g_replays));
    std::error_code error;
    std::filesystem::remove_all(directory, error);
    std::filesystem::create_directories(directory, error);

    // Shared with threads that may outlive this call if the layer never returns.
    struct OpState {
        bool done{false};
        XrResult result{XR_SUCCESS};
        XrTime display_time{0};
        Clock::time_point entered{}, returned{};
        double late_ms{0};
    };
    struct Shared {
        std::mutex mutex;
        std::condition_variable cv;
        std::vector<OpState> ops;
        std::size_t entered{0};  // ops enter in the recorded order
        std::size_t finished{0}; // threads
        std::uint64_t progress{0};
        std::vector<std::optional<std::size_t>> in_flight; // by thread
        std::atomic<bool> abort{false};
    };
    const auto shared = std::make_shared<Shared>();
    shared->ops.resize(plan.ops.size());
    shared->in_flight.resize(plan.threads.size());
    const auto runtime = std::make_shared<ScriptedRuntime>(plan, options.speed);

    TurboFrameTestPeer::Prepare(result.mode == Mode::kSequenced ? depthxr::TurboPacingMode::kSequenced
                                                                : depthxr::TurboPacingMode::kAsync,
                                &ScriptedRuntime::WaitFrame, &ScriptedRuntime::BeginFrame, &ScriptedRuntime::EndFrame);
    if (result.mode == Mode::kPassThrough) TurboFrameTestPeer::DisableTurbo();
    if (!plan.waits.empty()) {
        TurboFrameTestPeer::SeedPrediction(plan.waits.front().display_time - plan.waits.front().period,
                                           plan.waits.front().period);
    }
    const std::filesystem::path log = TurboFrameTestPeer::StartRecorder(directory / "replay.log");

    const auto start = Clock::now() + 20ms;
    // The plan outlives the threads only if they finish: an abandoned thread
    // is never let past its current call (abort), so it reads no more of it.
    const auto thread_main = [shared, runtime, &plan, start, scaled](std::size_t thread) {
        std::optional<Clock::time_point> previous_return;
        for (std::size_t index = 0; index < plan.ops.size(); ++index) {
            const PlanOp& op = plan.ops[index];
            if (op.thread != thread) continue;
            const auto due = previous_return ? *previous_return + scaled(op.think_ns) : start + scaled(op.at_ns);
            SleepUntil(due, shared->abort);
            XrTime display_time = 0;
            {
                std::unique_lock lock(shared->mutex);
                shared->cv.wait(lock, [&] {
                    return shared->abort.load() ||
                           (shared->entered == index &&
                            std::all_of(op.after.begin(), op.after.end(),
                                        [&](std::size_t earlier) { return shared->ops[earlier].done; }));
                });
                if (shared->abort.load()) break;
                if (op.kind == AppCall::kEnd) {
                    // The time the replay's own wait returned; a wait that
                    // failed here returned none, and its recorded place in
                    // the runtime's sequence stands in.
                    display_time = op.time_offset_ns;
                    if (op.time_from) display_time += shared->ops[*op.time_from].display_time;
                }
                ++shared->entered;
                ++shared->progress;
                shared->in_flight[thread] = index;
                shared->ops[index].entered = Clock::now();
                shared->ops[index].late_ms =
                    std::chrono::duration<double, std::milli>(shared->ops[index].entered - due).count();
                shared->cv.notify_all();
            }
            XrResult call_result = XR_SUCCESS;
            XrFrameState state{XR_TYPE_FRAME_STATE};
            if (op.kind == AppCall::kWait) {
                const XrFrameWaitInfo info{XR_TYPE_FRAME_WAIT_INFO};
                call_result = TurboFrameTestPeer::Layer().WaitFrame(ReplaySession(), &info, &state);
            } else if (op.kind == AppCall::kBegin) {
                const XrFrameBeginInfo info{XR_TYPE_FRAME_BEGIN_INFO};
                call_result = TurboFrameTestPeer::Layer().BeginFrame(ReplaySession(), &info);
            } else {
                XrFrameEndInfo info{XR_TYPE_FRAME_END_INFO};
                info.displayTime = display_time;
                info.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
                call_result = TurboFrameTestPeer::ForwardEndFrame(ReplaySession(), &info);
            }
            previous_return = Clock::now();
            {
                std::scoped_lock lock(shared->mutex);
                OpState& done = shared->ops[index];
                done.done = true;
                done.result = call_result;
                done.returned = *previous_return;
                if (op.kind == AppCall::kWait && XR_SUCCEEDED(call_result)) done.display_time = state.predictedDisplayTime;
                shared->in_flight[thread].reset();
                ++shared->progress;
            }
            shared->cv.notify_all();
        }
        {
            std::scoped_lock lock(shared->mutex);
            ++shared->finished;
        }
        shared->cv.notify_all();
    };
    std::vector<std::thread> threads;
    for (std::size_t thread = 0; thread < plan.threads.size(); ++thread) threads.emplace_back(thread_main, thread);

    // Bounded completion: the replay is stuck once nothing has entered or
    // returned for far longer than the recording was ever quiet.
    const auto quiet_bound = 5s + 3 * scaled(plan.longest_quiet_ns);
    bool completed = true;
    {
        std::unique_lock lock(shared->mutex);
        for (;;) {
            const std::uint64_t progress = shared->progress;
            if (shared->cv.wait_for(lock, quiet_bound,
                                    [&] { return shared->finished == threads.size(); })) break;
            if (shared->progress != progress) continue;
            completed = false;
            std::ostringstream stuck;
            for (std::size_t thread = 0; thread < shared->in_flight.size(); ++thread) {
                if (!shared->in_flight[thread]) continue;
                const std::size_t index = *shared->in_flight[thread];
                stuck << (stuck.tellp() > 0 ? "; " : "") << "thread " << plan.threads[thread] << " inside "
                      << Name(plan.ops[index].kind) << " (call " << index + 1 << " of " << plan.ops.size() << ")";
            }
            if (stuck.tellp() == 0) stuck << "no call in flight; " << shared->entered << " of " << plan.ops.size() << " issued";
            result.seen.stuck = stuck.str();
            break;
        }
    }
    result.seconds = std::chrono::duration<double>(Clock::now() - start).count();
    if (!completed) {
        // Let go of everything the scripted runtime holds; a thread held by
        // the layer itself stays where it is.
        shared->abort.store(true);
        runtime->ReleaseAll();
        std::unique_lock lock(shared->mutex);
        shared->cv.notify_all();
        result.threads_abandoned =
            !shared->cv.wait_for(lock, 5s, [&] { return shared->finished == threads.size(); });
    }
    for (auto& thread : threads) {
        if (result.threads_abandoned) thread.detach();
        else thread.join();
    }

    Observed seen = runtime->Seen();
    seen.completed = completed;
    seen.stuck = result.seen.stuck;
    result.runtime_calls = runtime->Calls();
    {
        std::scoped_lock lock(shared->mutex);
        double late_sum = 0;
        std::size_t issued = 0;
        for (std::size_t index = 0; index < plan.ops.size(); ++index) {
            const OpState& op = shared->ops[index];
            if (op.entered == Clock::time_point{}) continue;
            ++issued;
            late_sum += std::max(0.0, op.late_ms);
            result.late_max_ms = std::max(result.late_max_ms, op.late_ms);
            if (!op.done) continue;
            const int kind = static_cast<int>(plan.ops[index].kind);
            result.inside_ms[kind] += std::chrono::duration<double, std::milli>(op.returned - op.entered).count();
            if (XR_FAILED(op.result)) {
                ++seen.app_failures[kind];
            } else if (plan.ops[index].kind == AppCall::kWait) {
                seen.waits.push_back({(op.entered - start).count(), (op.returned - start).count(), op.display_time});
            }
        }
        if (issued) result.late_mean_ms = late_sum / static_cast<double>(issued);
    }
    if (result.threads_abandoned) {
        // The layer cannot be reset under a thread still inside it, and its
        // recorder is left running; the caller exits the process.
        result.seen = std::move(seen);
        return result;
    }
    runtime->ReleaseAll();
    TurboFrameTestPeer::EndRecorder();
    TurboFrameTestPeer::Cleanup();

    // The layer's own account of the replay.
    const std::vector<std::filesystem::path> parts{depthxr::TurboTimingTrace::RecorderPath(log, 0),
                                                   depthxr::TurboTimingTrace::RecorderPath(log, 1)};
    const Trace trace = LoadTrace(parts);
    if (!trace.captures.empty()) {
        seen.recorder_read = true;
        result.replayed = Reconstruct(trace.captures.back());
        for (const Incident& incident : result.replayed->incidents) ++seen.incidents[incident.kind];
    }
    if (keep) {
        for (const auto& part : parts) {
            if (std::filesystem::exists(part, error)) result.recorder_files.push_back(part);
        }
    } else {
        TurboFrameTestPeer::ReleaseLog(std::filesystem::temp_directory_path() / "vxr-replay-idle.log");
        std::filesystem::remove_all(directory, error);
    }
    result.seen = std::move(seen);
    return result;
}

// --- Summary ---------------------------------------------------------------------

std::string Ms(std::int64_t ns) {
    std::ostringstream text;
    text.setf(std::ios::fixed);
    text.precision(2);
    text << static_cast<double>(ns) / 1e6;
    return text.str();
}

// "median 6.01 / max 7.20 ms" of a set of durations.
template <typename Calls> std::string Durations(const Calls& calls) {
    std::vector<std::int64_t> durations;
    for (const auto& call : calls) {
        if (call.complete) durations.push_back(call.duration_ns);
    }
    if (durations.empty()) return "no completed call";
    std::sort(durations.begin(), durations.end());
    return "median " + Ms(durations[durations.size() / 2]) + " / max " + Ms(durations.back()) + " ms";
}

void PrintTrace(const Trace& trace, std::size_t chosen) {
    std::cout << "Trace: " << trace.stats.events << " events in " << trace.stats.lines << " lines ("
              << trace.stats.malformed << " not events, " << trace.stats.cut_tail << " cut last lines dropped), "
              << trace.captures.size() << " capture" << (trace.captures.size() == 1 ? "" : "s") << ".\n";
    for (std::size_t i = 0; i < trace.captures.size(); ++i) {
        const Capture& capture = trace.captures[i];
        std::cout << "  capture " << i << (i == chosen ? " (replayed)" : "") << ": startUnixMs=" << capture.start_unix_ms
                  << ", " << capture.events.size() << " events, seq " << capture.events.front().seq << ".."
                  << capture.events.back().seq << ", missing=" << capture.missing << ", duplicates="
                  << capture.duplicates << ", conflicts=" << capture.conflicts
                  << (capture.head_lost ? ", starts mid-session" : "") << "\n";
    }
}

void PrintRecording(const char* title, const Recording& recording) {
    std::map<std::uint64_t, std::array<std::uint64_t, 3>> by_thread;
    std::uint64_t fabricated = 0, passed = 0;
    std::vector<AppOp> calls[3];
    for (const AppOp& op : recording.ops) {
        ++by_thread[op.thread][static_cast<int>(op.kind)];
        calls[static_cast<int>(op.kind)].push_back(op);
        if (op.kind == AppCall::kWait) {
            if (op.fabricated) ++fabricated;
            else if (op.reached_runtime) ++passed;
        }
    }
    std::cout << title << ": " << Ms(recording.last_ns - recording.first_ns) << " ms of history.\n"
              << "  application: " << calls[0].size() << " waits (" << fabricated << " answered by Turbo, " << passed
              << " by the runtime), " << calls[1].size() << " begins, " << calls[2].size() << " ends on "
              << by_thread.size() << " thread" << (by_thread.size() == 1 ? "" : "s") << "\n";
    for (const auto& [thread, counts] : by_thread) {
        std::cout << "    thread " << thread << ": " << counts[0] << " waits, " << counts[1] << " begins, "
                  << counts[2] << " ends\n";
    }
    std::cout << "    wait " << Durations(calls[0]) << "; begin " << Durations(calls[1]) << "; end "
              << Durations(calls[2]) << "\n"
              << "  runtime: " << recording.waits.size() << " waits (" << Durations(recording.waits) << "), "
              << recording.begins.size() << " begins (" << Durations(recording.begins) << "), "
              << recording.ends.size() << " ends (" << Durations(recording.ends) << ")\n"
              << "  Turbo: " << recording.async_waits << " async and " << recording.sequenced_waits
              << " sequenced waits answered from its cache; " << recording.turbo_states.size()
              << " engagement changes; " << recording.raises << " raised display times\n"
              << "  not replayed: " << recording.swapchain_calls << " swapchain image calls, " << recording.locates
              << " view locates\n"
              << "  incidents: " << recording.incidents.size() << "; calls open at the start "
              << recording.returns_without_entry << ", at the end " << recording.calls_left_open
              << "; return records lost " << recording.returns_lost << "; records dropped "
              << recording.records_dropped << "\n";
}

void PrintPlan(const Plan& plan) {
    std::cout << "Plan: " << Name(plan.mode) << " pacing, " << plan.ops.size() << " application calls on "
              << plan.threads.size() << " thread" << (plan.threads.size() == 1 ? "" : "s") << " over "
              << Ms(plan.duration_ns) << " ms (" << plan.trimmed_ops << " calls before the first xrEndFrame left out); "
              << "runtime script: " << plan.waits.size() << " waits, " << plan.begins.size() << " begins, "
              << plan.ends.size() << " ends; interlocked runtime: " << (plan.interlocked ? "yes" : "no") << " ("
              << plan.interlock_evidence << " begins accepted during a wait).\n";
    for (const auto& [kind, times] : plan.incidents) std::cout << "  recorded: \"" << kind << "\" x" << times << "\n";
    std::cout << "Approximate (the trace does not hold what a faithful replay needs):\n";
    for (const std::string& line : plan.approximate) std::cout << "  - " << line << "\n";
}

void PrintResult(const Plan& plan, const ReplayResult& result, const Verdict& verdict) {
    const Observed& seen = result.seen;
    std::cout << "Replay (" << Name(result.mode) << "): " << (seen.completed ? "completed" : "DID NOT COMPLETE")
              << " in " << result.seconds << " s (" << static_cast<double>(plan.duration_ns) / 1e9
              << " s recorded); calls issued late by mean " << result.late_mean_ms << " ms, max "
              << result.late_max_ms << " ms.\n";
    double recorded_ms[3]{}, between_ms = 0;
    for (const PlanOp& op : plan.ops) {
        recorded_ms[static_cast<int>(op.kind)] += static_cast<double>(op.recorded_duration_ns) / 1e6;
        between_ms += static_cast<double>(op.think_ns) / 1e6;
    }
    std::cout << "  time inside application calls, replay / recorded ms: waits " << result.inside_ms[0] << " / "
              << recorded_ms[0] << ", begins " << result.inside_ms[1] << " / " << recorded_ms[1] << ", ends "
              << result.inside_ms[2] << " / " << recorded_ms[2] << "; between calls (kept as recorded) "
              << between_ms << "\n"
              << "  runtime saw " << seen.runtime_calls[0] << " waits, " << seen.runtime_calls[1] << " begins, "
              << seen.runtime_calls[2] << " ends; " << seen.discarded_begins << " begins discarded a begun frame\n"
              << "  application saw " << seen.waits.size() << " successful waits; failures: "
              << seen.app_failures[0] << " waits, " << seen.app_failures[1] << " begins, " << seen.app_failures[2]
              << " ends\n";
    if (result.replayed) {
        std::uint64_t fabricated = 0;
        for (const AppOp& op : result.replayed->ops) fabricated += op.fabricated ? 1 : 0;
        std::cout << "  the layer answered " << fabricated << " waits from Turbo's cache; its recorder shows "
                  << result.replayed->incidents.size() << " incidents\n";
    }
    for (const auto& [kind, times] : seen.incidents) std::cout << "  replay: \"" << kind << "\" x" << times << "\n";
    for (const auto& file : result.recorder_files) std::cout << "  kept: " << file.string() << "\n";
    for (const std::string& note : verdict.notes) std::cout << "  note: " << note << "\n";
    std::cout << "Invariants: " << (verdict.Ok() ? "PASS" : "FAIL")
              << " (bounded completion, runtime call order, rising display times, no new fault)\n";
    for (const std::string& failure : verdict.failures) std::cout << "  FAILED " << failure << "\n";
}

// --- Synthetic traces --------------------------------------------------------------

// Recorder text written record by record, in the recorder's own format.
class TraceText {
  public:
    explicit TraceText(std::int64_t start_unix_ms = 1'790'000'000'000) : start_unix_ms_(start_unix_ms) {}
    std::uint64_t NextId() { return ++id_; }
    void Record(std::int64_t ns, std::uint64_t thread, const char* name, std::uint64_t id = 0, std::int64_t a = 0,
                std::int64_t b = 0, std::int64_t c = 0, Phase phase = Phase::kNone) {
        TraceEvent event;
        event.name = name;
        event.ns = ns;
        event.thread = thread;
        event.id = id;
        event.seq = ++seq_;
        event.a = a;
        event.b = b;
        event.c = c;
        event.unix_ms = start_unix_ms_ + ns / 1'000'000;
        event.phase = phase;
        lines_.push_back(FormatEvent(event));
    }
    // A watched call's entry; the returned token closes it.
    std::uint64_t Enter(std::int64_t ns, std::uint64_t thread, const char* name) {
        const std::uint64_t token = ++token_;
        Record(ns, thread, name, token, 0, 0, 0, Phase::kEnter);
        return token;
    }
    void Exit(std::int64_t ns, std::uint64_t thread, const char* name, std::uint64_t token, std::int64_t entered_ns) {
        Record(ns, thread, name, token, ns - entered_ns, 0, 0, Phase::kExit);
    }
    const std::vector<std::string>& Lines() const { return lines_; }
    static std::string Join(const std::vector<std::string>& lines, std::size_t from, std::size_t to) {
        std::string text;
        for (std::size_t i = from; i < to && i < lines.size(); ++i) text += lines[i] + '\n';
        return text;
    }
    std::string Text() const { return Join(lines_, 0, lines_.size()); }

  private:
    std::int64_t start_unix_ms_;
    std::uint64_t seq_{0}, id_{0}, token_{0};
    std::vector<std::string> lines_;
};

constexpr std::int64_t kPeriod = 11'111'111;
constexpr std::int64_t kFirstDisplayTime = 50'000'000'000'000;
constexpr std::int64_t kWaitNs = 6'000'000, kBeginNs = 200'000, kRenderNs = 3'000'000, kEndNs = 1'000'000;
constexpr int kTimeInvalid = -30; // XR_ERROR_TIME_INVALID

struct SyntheticApp {
    int frames{24};
    // Thread 200 waits; thread 100 begins and ends.
    bool wait_thread{false};
    // The runtime refuses this frame's xrEndFrame (XR_ERROR_TIME_INVALID).
    std::optional<int> failed_end;
};

// An application on a runtime with Turbo off: every call reaches the runtime.
TraceText PassThroughTrace(const SyntheticApp& app) {
    TraceText text;
    constexpr std::uint64_t kRender = 100, kWaiter = 200;
    const std::uint64_t waiter = app.wait_thread ? kWaiter : kRender;
    for (int frame = 0; frame < app.frames; ++frame) {
        const std::int64_t t0 = 1'000'000 + frame * kPeriod;
        const std::int64_t display_time = kFirstDisplayTime + frame * kPeriod;
        // xrWaitFrame.
        const auto app_wait = text.Enter(t0, waiter, "app.wait");
        const auto wait_id = text.NextId();
        text.Record(t0 + 1'000, waiter, "wait.enter", wait_id);
        const auto runtime_wait = text.Enter(t0 + 2'000, waiter, "runtime.wait");
        const std::int64_t waited = t0 + 2'000 + kWaitNs;
        text.Record(waited, waiter, "runtime.wait.return", text.NextId(), display_time, kPeriod, 0);
        text.Exit(waited + 1'000, waiter, "runtime.wait", runtime_wait, t0 + 2'000);
        text.Record(waited + 2'000, waiter, "wait.return", wait_id, display_time, kPeriod, 0);
        text.Exit(waited + 3'000, waiter, "app.wait", app_wait, t0);
        // xrBeginFrame.
        const std::int64_t t1 = waited + 100'000;
        const auto app_begin = text.Enter(t1, kRender, "app.begin");
        const auto runtime_begin = text.Enter(t1 + 1'000, kRender, "runtime.begin");
        text.Exit(t1 + 1'000 + kBeginNs, kRender, "runtime.begin", runtime_begin, t1 + 1'000);
        text.Exit(t1 + 2'000 + kBeginNs, kRender, "app.begin", app_begin, t1);
        // xrEndFrame.
        const std::int64_t t2 = t1 + kBeginNs + kRenderNs;
        const auto app_end = text.Enter(t2, kRender, "app.end");
        const auto forward = text.Enter(t2 + 1'000, kRender, "forward.end");
        const auto submit_id = text.NextId();
        text.Record(t2 + 2'000, kRender, "submit.enter", submit_id, display_time, 1);
        const auto runtime_end = text.Enter(t2 + 3'000, kRender, "runtime.end");
        text.Exit(t2 + 3'000 + kEndNs, kRender, "runtime.end", runtime_end, t2 + 3'000);
        if (app.failed_end == frame) text.Record(t2 + 4'000 + kEndNs, kRender, "submit.return", submit_id, kTimeInvalid);
        text.Exit(t2 + 5'000 + kEndNs, kRender, "forward.end", forward, t2 + 1'000);
        text.Exit(t2 + 6'000 + kEndNs, kRender, "app.end", app_end, t2);
    }
    return text;
}

Recording Read(const std::string& text) {
    ParseStats stats;
    const Trace trace = Merge({ParseText(text, stats)}, stats);
    if (trace.captures.size() != 1) throw std::runtime_error("A synthetic trace did not read as one capture");
    return Reconstruct(trace.captures.front());
}

// --- Self tests --------------------------------------------------------------------

void Check(bool ok, const std::string& message) {
    if (!ok) throw std::runtime_error(message);
}

std::string Describe(const Verdict& verdict) {
    std::string text;
    for (const std::string& failure : verdict.failures) text += "\n    " + failure;
    return text;
}

template <typename Predicate> bool Eventually(Predicate predicate) {
    const auto deadline = Clock::now() + 5s;
    do {
        if (predicate()) return true;
        std::this_thread::sleep_for(20ms);
    } while (Clock::now() < deadline);
    return false;
}

// The parser against the recorder itself: every line it writes reads back,
// and formats back to the same text.
void TestParserReadsTheRecorder(const std::filesystem::path& root) {
    depthxr::Logger logger;
    logger.Initialize(root / "format.log");
    logger.SetLevel(depthxr::LogLevel::Debug);
    depthxr::TurboTimingTrace trace;
    trace.Start(logger);
    const auto log = logger.ActiveLogPath();
    {
        const auto call = trace.Watch("runtime.wait");
        trace.Record("runtime.wait.return", trace.NextId(), 18'956'319'169'600, 8'333'332, 0);
    }
    trace.Record("fault.end", 0, -30, 18'956'319'169'600);
    trace.Record("submit.return", trace.NextId(), -30);
    trace.Stop();
    const std::string text = ReadFile(depthxr::TurboTimingTrace::RecorderPath(log, 0));
    ParseStats stats;
    const auto events = ParseText(text, stats);
    // capture.resume, the watched call's entry and return, and three records.
    Check(stats.malformed == 0 && stats.cut_tail == 0 && events.size() == 6,
          "The recorder's own lines did not all read as events: " + text);
    std::string formatted;
    for (const auto& event : events) formatted += FormatEvent(event) + '\n';
    Check(formatted == text, "A recorder line does not format back to its own text");
    Check(events[0].name == "capture.resume" && events[0].seq == 1 && events[0].unix_ms.has_value(),
          "The capture's first record was not read");
    Check(events[1].name == "runtime.wait" && events[1].phase == Phase::kEnter &&
              events[3].name == "runtime.wait" && events[3].phase == Phase::kExit && events[3].id == events[1].id &&
              events[3].a == events[3].ns - events[1].ns && events[3].thread == GetCurrentThreadId(),
          "A watched call's entry and return were not read as a pair");
    Check(events[2].name == "runtime.wait.return" && events[2].a == 18'956'319'169'600 &&
              events[2].b == 8'333'332 && events[2].c == 0 && events[2].phase == Phase::kNone,
          "A record's three values were not read");
    Check(events[4].name == "fault.end" && events[4].a == -30 && IncidentKind(events[4]) == "fault.end result=-30",
          "A negative value or a fault's kind was not read");
    const Recording recording = Reconstruct(Merge({events}).captures.front());
    Check(recording.waits.size() == 1 && recording.waits[0].complete && recording.waits[0].returned &&
              recording.waits[0].display_time == 18'956'319'169'600 && recording.waits[0].period == 8'333'332 &&
              !recording.waits[0].should_render && recording.incidents.size() == 1,
          "The recorder's runtime wait was not rebuilt from its records");
}

void TestParserLines() {
    const std::string good = "ns=1500000 thread=7 id=3 event=wait.return a=50 b=-2 c=0 seq=9 unixMs=1790000000001";
    const auto event = ParseLine(good);
    Check(event && event->ns == 1'500'000 && event->thread == 7 && event->id == 3 && event->name == "wait.return" &&
              event->a == 50 && event->b == -2 && event->c == 0 && event->seq == 9 &&
              event->unix_ms == 1'790'000'000'001 && event->phase == Phase::kNone,
          "A recorder line was not read");
    Check(ParseLine(good + " phase=stall")->phase == Phase::kStall && ParseLine(good + "\r").has_value(),
          "A phase or a carriage return was not read");
    // The ordinary log's sampled copy, behind whatever the logger writes first.
    const auto sampled = ParseLine("[2026-11-20 10:00:00.000] [debug] Turbo-trace " + good);
    Check(sampled && *sampled == *event, "A sampled copy in the ordinary log was not read");
    // A field the reader does not know, and a line without unixMs.
    Check(ParseLine(good + " future=12").has_value(), "An unknown field made a line unreadable");
    const auto bare = ParseLine("ns=1 thread=2 id=3 event=x a=4 b=5 c=6 seq=7");
    Check(bare && !bare->unix_ms, "A line without unixMs was not read");
    for (const char* bad : {
             "",                                                          // nothing
             "=7 id=3 event=wait.return a=50 b=-2 c=0 seq=9",             // cut at the start, mid-field
             "000 thread=7 id=3 event=wait.return a=50 b=-2 c=0 seq=9",   // cut inside ns
             "ns=1500000 thread=7 id=3 event=wait.return a=50 b=-2",      // cut before c and seq
             "ns=1500000 thread=7 id=3 event=wait.return a=50 b=-2 c=0 seq=",    // cut inside seq
             "ns=1500000 thread=7 id=3 event=wait.return a=5x b=-2 c=0 seq=9",   // not a number
             "ns=1500000 thread=7 id=3 event=wait.return a=50 b=-2 c=0 seq=9 phase=ent", // cut inside phase
             "ns=1 ns=2 thread=7 id=3 event=x a=0 b=0 c=0 seq=9",         // a field twice
             "Turbo: fabricated xrWaitFrame return, predictedDisplayTime=5",     // other log text
         }) {
        Check(!ParseLine(bad), std::string("A line that is no event was read as one: ") + bad);
    }
    // A file: a cut first line, a blank line, Windows line ends, and a last
    // line without its newline, which is dropped although it still reads.
    ParseStats stats;
    const auto events = ParseText("=7 id=3 event=cut a=0 b=0 c=0 seq=1\n" + good + "\r\n\n" +
                                      "ns=2000000 thread=7 id=0 event=next a=0 b=0 c=0 seq=10 unixMs=1790000000002\n" +
                                      "ns=3000000 thread=7 id=0 event=tail a=0 b=0 c=0 seq=11 unixMs=17900",
                                  stats);
    Check(events.size() == 2 && events[0].name == "wait.return" && events[1].name == "next" && stats.lines == 4 &&
              stats.events == 2 && stats.malformed == 1 && stats.cut_tail == 1,
          "A file's cut first and last lines were not set aside");
}

// The two rotating parts in either order, a frozen snapshot beside them, a
// part holding the end of an earlier capture, and a gap.
void TestRotation() {
    const TraceText text = PassThroughTrace({.frames = 12});
    const auto& lines = text.Lines();
    const std::size_t total = lines.size();
    const std::size_t head = 30, split = 150; // the oldest 30 records rotated away
    Check(total > split + 20, "The rotation test's trace is too short");
    const std::string older = TraceText::Join(lines, head, split);
    const std::string newer = TraceText::Join(lines, split, total);
    const auto join = [](const std::vector<std::string>& texts) {
        ParseStats stats;
        std::vector<std::vector<TraceEvent>> files;
        for (const std::string& file : texts) files.push_back(ParseText(file, stats));
        return Merge(files, stats);
    };
    const Trace newer_first = join({newer, older});
    const Trace older_first = join({older, newer});
    Check(newer_first.captures.size() == 1 && older_first.captures.size() == 1 &&
              newer_first.captures[0].events == older_first.captures[0].events,
          "The two parts read differently in the other order");
    const Capture& capture = newer_first.captures[0];
    Check(capture.events.size() == total - head && capture.events.front().seq == head + 1 &&
              capture.events.back().seq == total && capture.missing == 0 && capture.duplicates == 0 &&
              capture.conflicts == 0 && capture.head_lost && capture.start_unix_ms == 1'790'000'000'000,
          "The two parts did not join into one capture in record order");

    // A frozen snapshot is a copy of both parts, older first: read beside
    // them, every record counts once.
    const Trace with_snapshot = join({newer, older + newer, older});
    Check(with_snapshot.captures.size() == 1 && with_snapshot.captures[0].events == capture.events &&
              with_snapshot.captures[0].duplicates == total - head && with_snapshot.captures[0].conflicts == 0,
          "A snapshot read beside the parts it copies added records");

    // Part 1 was cut mid-line by an export, and part 0 ends mid-write.
    const Trace cut = join({newer.substr(0, newer.size() - 9), older.substr(17)});
    Check(cut.captures.size() == 1 && cut.captures[0].events.size() == total - head - 2 &&
              cut.captures[0].events.front().seq == head + 2 && cut.captures[0].events.back().seq == total - 1 &&
              cut.stats.malformed == 1 && cut.stats.cut_tail == 1 && cut.captures[0].missing == 0,
          "Cut first and last lines were not dropped from the joined parts");

    // Records lost between the parts leave a counted gap.
    const Trace gap = join({TraceText::Join(lines, split + 5, total), older});
    Check(gap.captures.size() == 1 && gap.captures[0].missing == 5, "Lost records between the parts were not counted");

    // The older part still holds the end of an earlier session's capture: seq
    // and ns start again, and the capture's own start time tells them apart.
    TraceText earlier_text(1'789'999'000'000);
    for (int i = 0; i < 40; ++i) earlier_text.Record(i * 1'000'000, 100, "earlier.session", 0, i);
    const std::string earlier = TraceText::Join(earlier_text.Lines(), 25, 40);
    const Trace two = join({newer, earlier + older});
    Check(two.captures.size() == 2 && two.captures[0].start_unix_ms == 1'789'999'000'000 &&
              two.captures[0].events.size() == 15 && two.captures[1].events == capture.events,
          "An earlier capture in the same part was not kept apart");
    // Without unixMs, seq starting again is what separates them.
    const auto strip = [](std::string file) {
        for (std::size_t at; (at = file.find(" unixMs=")) != std::string::npos;) {
            file.erase(at, file.find_first_of(" \n", at + 1) - at);
        }
        return file;
    };
    const Trace bare = join({strip(earlier + older), strip(newer)});
    Check(bare.captures.size() == 2 && bare.captures[0].events.size() == 15 &&
              bare.captures[1].events.size() == total - head && bare.captures[1].start_unix_ms == 0,
          "Captures without unixMs were not separated where seq starts again");
}

// The recorder's real rotation: enough records to roll both parts over, read
// back as one gapless run ending in the newest record.
void TestRecorderRotation(const std::filesystem::path& root) {
    depthxr::Logger logger;
    logger.Initialize(root / "rotation.log");
    logger.SetLevel(depthxr::LogLevel::Debug);
    depthxr::TurboTimingTrace trace;
    trace.Start(logger);
    const auto log = logger.ActiveLogPath();
    const std::vector<std::filesystem::path> parts{depthxr::TurboTimingTrace::RecorderPath(log, 0),
                                                   depthxr::TurboTimingTrace::RecorderPath(log, 1)};
    for (int i = 0; i < 130000; ++i) {
        trace.Record("rotation.fill", trace.NextId(), i);
        if (i % 1024 == 0) {
            while (depthxr::TurboTraceTestPeer::QueueHalfFull(trace)) std::this_thread::yield();
        }
    }
    Check(Eventually([&] {
              trace.Record("rotation.marker", trace.NextId());
              return ReadFile(parts[0]).find("event=rotation.marker") != std::string::npos ||
                     ReadFile(parts[1]).find("event=rotation.marker") != std::string::npos;
          }),
          "The recorder did not write its newest record");
    trace.Stop();
    const Trace forward = LoadTrace(parts);
    const Trace backward = LoadTrace({parts[1], parts[0]});
    Check(forward.captures.size() == 1 && backward.captures.size() == 1 &&
              forward.captures[0].events == backward.captures[0].events,
          "The recorder's two parts read differently in the other order");
    const Capture& capture = forward.captures[0];
    Check(forward.stats.malformed == 0 && forward.stats.cut_tail == 0 && capture.head_lost &&
              capture.missing == 0 && capture.conflicts == 0 && capture.duplicates == 0 &&
              capture.events.size() > 30000 &&
              std::any_of(capture.events.end() - 4, capture.events.end(),
                          [](const TraceEvent& event) { return event.name == "rotation.marker"; }),
          "The recorder's rotated history did not read as one gapless run: " + std::to_string(capture.events.size()) +
              " events, " + std::to_string(capture.missing) + " missing");
}

void TestReconstruction() {
    // One thread, with the runtime refusing the fifth frame.
    const Recording recording = Read(PassThroughTrace({.frames = 8, .failed_end = 4}).Text());
    Check(recording.ops.size() == 24 && recording.waits.size() == 8 && recording.begins.size() == 8 &&
              recording.ends.size() == 8 && recording.incidents.empty() && recording.calls_left_open == 0,
          "The application's and the runtime's calls were not all rebuilt");
    for (int frame = 0; frame < 8; ++frame) {
        const AppOp& wait = recording.ops[frame * 3];
        const AppOp& begin = recording.ops[frame * 3 + 1];
        const AppOp& end = recording.ops[frame * 3 + 2];
        const std::int64_t display_time = kFirstDisplayTime + frame * kPeriod;
        Check(wait.kind == AppCall::kWait && begin.kind == AppCall::kBegin && end.kind == AppCall::kEnd &&
                  wait.thread == 100 && wait.complete && wait.traced && wait.returned && !wait.fabricated &&
                  wait.reached_runtime && wait.display_time == display_time && wait.period == kPeriod &&
                  wait.result == 0 && wait.enter_ns == 1'000'000 + frame * kPeriod &&
                  wait.duration_ns == kWaitNs + 5'000 && begin.reached_runtime &&
                  end.submitted_time == display_time && end.layer_count == 1 && !end.below_public_entry,
              "An application frame's calls were not rebuilt as recorded");
        const RuntimeWait& runtime_wait = recording.waits[frame];
        Check(runtime_wait.duration_ns == kWaitNs + 1'000 && runtime_wait.display_time == display_time &&
                  runtime_wait.period == kPeriod && runtime_wait.result == 0 && !runtime_wait.should_render &&
                  recording.begins[frame].duration_ns == kBeginNs && !recording.begins[frame].result &&
                  recording.ends[frame].duration_ns == kEndNs && recording.ends[frame].display_time == display_time &&
                  recording.ends[frame].result == (frame == 4 ? std::optional<int>(kTimeInvalid) : std::nullopt),
              "A runtime call's duration, prediction or result was not rebuilt as recorded");
    }
    const Plan plan = BuildPlan(recording);
    // The replay starts at the first end: its wait and begin are left out.
    Check(plan.blockers.empty() && plan.mode == Mode::kPassThrough && plan.trimmed_ops == 2 &&
              plan.ops.size() == 22 && plan.threads == std::vector<std::uint64_t>{100} && plan.waits.size() == 7 &&
              plan.begins.size() == 7 && plan.ends.size() == 8 && plan.ends[4].result == kTimeInvalid &&
              plan.failed_runtime[2] == 1 && !plan.interlocked && !plan.initial_wait_token &&
              plan.predictions_monotonic,
          "The plan does not hold the recording from its first xrEndFrame on");
    // The first end's wait is older than the plan: it submits its recorded
    // time. Every later end submits what its own frame's wait returns.
    Check(!plan.ops[0].time_from && plan.ops[0].time_offset_ns == kFirstDisplayTime &&
              plan.ops[3].kind == AppCall::kEnd && plan.ops[3].time_from == 1 && plan.ops[3].time_offset_ns == 0 &&
              plan.ops[1].think_ns == kPeriod - (kWaitNs + kBeginNs + kRenderNs + kEndNs + 108'000),
          "An end is not tied to the wait that returned its display time");

    // A history that starts inside a call: the return's age places the entry.
    // Here the runtime's wait and the application's around it.
    const TraceText three = PassThroughTrace({.frames = 3});
    const auto& lines = three.Lines();
    const Recording partial = Read(TraceText::Join(lines, 4, lines.size()));
    Check(partial.returns_without_entry == 2 && partial.ops.size() == 9 && partial.ops[0].head_partial &&
              partial.waits.size() == 3 && partial.waits[0].complete && !partial.waits[0].returned &&
              partial.ops[0].kind == AppCall::kWait && partial.ops[0].enter_ns == 1'000'000 &&
              partial.ops[0].complete && !partial.ops[0].traced,
          "A call open when the history starts was not placed by its return");

    // A second thread waiting ahead of the one that begins and ends.
    const Plan two = BuildPlan(Read(PassThroughTrace({.frames = 6, .wait_thread = true}).Text()));
    Check(two.threads == std::vector<std::uint64_t>({100, 200}) && two.ops.size() == 16 &&
              two.ops[1].kind == AppCall::kWait && two.ops[1].thread == 1 && two.ops[3].kind == AppCall::kEnd &&
              two.ops[3].thread == 0 && two.ops[3].time_from == 1 &&
              two.ops[2].after == std::vector<std::size_t>{1} && two.ops[4].after == std::vector<std::size_t>{3},
          "Two application threads were not kept apart, or an end lost the other thread's wait");

    // A history that ends inside a runtime wait (a hang): the wait is taken
    // to have lasted to the end of the history, and the app's call is kept.
    TraceText hung = PassThroughTrace({.frames = 3});
    const std::int64_t t = 1'000'000 + 3 * kPeriod;
    hung.Enter(t, 100, "app.wait");
    hung.Record(t + 1'000, 100, "wait.enter", hung.NextId());
    const auto held = hung.Enter(t + 2'000, 100, "runtime.wait");
    hung.Record(t + 2'500'000'000, 100, "runtime.wait", held, 2'499'998'000, 0, 0, Phase::kStall);
    const Recording stalled = Read(hung.Text());
    const Plan stalled_plan = BuildPlan(stalled);
    Check(stalled.calls_left_open == 2 && stalled.incidents.size() == 1 &&
              stalled.incidents[0].kind == "stall runtime.wait" && !stalled.ops.back().complete &&
              stalled_plan.waits.back().duration_ns == 2'499'998'000 &&
              stalled_plan.incidents.at("stall runtime.wait") == 1,
          "A runtime wait that never returned was not kept as a held call");

    // A return record dropped mid-history: the thread's next call of the
    // kind shows the call returned, and it takes its kind's median duration.
    std::vector<std::string> dropped = three.Lines();
    dropped.erase(dropped.begin() + 18 + 4); // the second frame's runtime.wait return
    const Recording lost = Read(TraceText::Join(dropped, 0, dropped.size()));
    const Plan lost_plan = BuildPlan(lost);
    Check(lost.returns_lost == 1 && lost.calls_left_open == 0 && lost.waits[1].return_lost &&
              !lost.waits[1].complete && lost.waits[1].returned && lost_plan.waits[0].duration_ns == kWaitNs + 1'000 &&
              lost_plan.waits[0].display_time == kFirstDisplayTime + kPeriod,
          "A dropped return record was taken for a call that never returned");

    // Shortened to three frames: the calls and the answers of those frames.
    Plan shortened = plan;
    Truncate(shortened, 3);
    Check(shortened.ops.size() == 7 && shortened.ops.back().kind == AppCall::kEnd && shortened.waits.size() == 2 &&
              shortened.begins.size() == 2 && shortened.ends.size() == 3 &&
              shortened.duration_ns == 2 * kPeriod + kEndNs + 6'000,
          "A shortened plan does not hold its first frames' calls and answers");

    // No end at all: nothing to start a replay from.
    Check(!BuildPlan(Read(TraceText::Join(lines, 0, 11))).blockers.empty(),
          "A history without an xrEndFrame was planned");
}

// The verdict against observations made up for it: each invariant fails on
// its own violation and on nothing else.
void TestVerdict() {
    const Plan plan = BuildPlan(Read(PassThroughTrace({.frames = 6, .failed_end = 3}).Text()));
    Observed clean;
    clean.completed = clean.recorder_read = true;
    clean.runtime_calls[0] = plan.waits.size();
    clean.runtime_calls[1] = plan.begins.size();
    clean.runtime_calls[2] = plan.ends.size();
    for (int i = 0; i < 5; ++i) clean.waits.push_back({i * 10, i * 10 + 5, 1000 + i});
    clean.app_failures[2] = 1; // the recorded refusal, passed on to the application
    Check(Judge(plan, clean).Ok(), "A clean replay was failed:" + Describe(Judge(plan, clean)));
    const auto fails = [&](const char* what, const std::function<void(Observed&)>& change, const char* text) {
        Observed seen = clean;
        change(seen);
        const Verdict verdict = Judge(plan, seen);
        Check(verdict.failures.size() == 1 && verdict.failures[0].find(text) != std::string::npos,
              std::string("The verdict did not fail exactly on ") + what + ":" + Describe(verdict));
    };
    fails("a replay that hung", [](Observed& seen) { seen.completed = false; seen.stuck = "x"; }, "deadlock");
    fails("a begin without a wait", [](Observed& seen) { seen.begins_without_wait = 1; }, "xrBeginFrame");
    fails("an end without a begin", [](Observed& seen) { seen.ends_without_begin = 2; }, "no begun frame");
    fails("two waits at once", [](Observed& seen) { seen.max_concurrent_waits = 2; }, "in flight at once");
    fails("two ends at once", [](Observed& seen) { seen.max_concurrent_ends = 2; }, "in flight at once");
    fails("a stale end", [](Observed& seen) { seen.stale_ends = 1; }, "older than the prediction");
    fails("a wait never let go", [](Observed& seen) { seen.waits_never_released = 1; }, "never begun");
    fails("a display time that did not rise", [](Observed& seen) { seen.waits[3].display_time = 1002; },
          "display times");
    fails("a display time that went back", [](Observed& seen) { seen.waits[4].display_time = 900; }, "display times");
    fails("a fault the recording lacks", [](Observed& seen) { seen.incidents["fault.end result=-30"] = 1; },
          "new fault");
    fails("a failed wait the recording lacks", [](Observed& seen) { seen.app_failures[0] = 1; }, "new fault");
    fails("an unread recorder", [](Observed& seen) { seen.recorder_read = false; }, "new fault");
    // Two waits that overlapped are not ordered against each other.
    Observed overlapping = clean;
    overlapping.waits[4] = {32, 60, 1003};
    Check(Judge(plan, overlapping).Ok(), "Two overlapping waits were ordered against each other");
    // A fault the recording has too is not new.
    Plan faulted = plan;
    faulted.incidents["fault.end result=-30"] = 1;
    Observed same_fault = clean;
    same_fault.incidents["fault.end result=-30"] = 2;
    const Verdict more = Judge(faulted, same_fault);
    Check(more.Ok() && !more.notes.empty(), "A fault the recording also has was failed, or went unremarked");
    // Turbo off passes a runtime's backward prediction through.
    Plan backward = plan;
    backward.predictions_monotonic = false;
    Observed passed = clean;
    passed.waits[2].display_time = 900;
    Check(Judge(backward, passed).Ok(), "A recorded runtime's own backward prediction was failed with Turbo off");
}

Verdict ReplayAndJudge(const Plan& plan, const ReplayOptions& options, ReplayResult& result) {
    result = RunReplay(plan, options);
    const Verdict verdict = Judge(plan, result.seen);
    if (result.threads_abandoned) {
        PrintResult(plan, result, verdict);
        std::cerr << "A replay left threads inside the layer; exiting.\n";
        std::cout.flush();
        std::_Exit(1);
    }
    return verdict;
}

// A synthetic application with Turbo off: the runtime sees exactly the
// recorded calls, in the recorded order.
void TestReplayPassThrough() {
    const Plan plan = BuildPlan(Read(PassThroughTrace({.frames = 20}).Text()));
    ReplayResult result;
    const Verdict verdict = ReplayAndJudge(plan, {}, result);
    Check(verdict.Ok(), "The pass-through replay failed its invariants:" + Describe(verdict));
    std::string expected = "E";
    for (int frame = 1; frame < 20; ++frame) expected += "WBE";
    Check(result.runtime_calls == expected, "The runtime did not see the recorded calls in order: " + result.runtime_calls);
    Check(result.seen.waits.size() == 19 && result.seen.waits.front().display_time == kFirstDisplayTime + kPeriod &&
              result.seen.waits.back().display_time == kFirstDisplayTime + 19 * kPeriod,
          "The application was not handed the recorded predictions");
    Check(result.replayed && result.replayed->ends.size() == 20 &&
              result.replayed->ends[0].display_time == kFirstDisplayTime &&
              result.replayed->ends[5].display_time == kFirstDisplayTime + 5 * kPeriod,
          "The replayed ends did not submit the times their waits returned");
    // Real time: 19 frames of a 6 ms wait, a begin, 3 ms of rendering and a 1 ms end.
    Check(result.seconds > 0.15 && result.seconds < 5.0,
          "The replay did not keep the recorded timing: " + std::to_string(result.seconds) + " s");
    std::cout << "  pass-through: " << result.seconds << " s, calls late by max " << result.late_max_ms << " ms\n";
}

// The recorded refusal of one frame is passed on, and is no new fault.
void TestReplayRecordedFailure() {
    const Plan plan = BuildPlan(Read(PassThroughTrace({.frames = 10, .failed_end = 5}).Text()));
    ReplayResult result;
    const Verdict verdict = ReplayAndJudge(plan, {}, result);
    Check(verdict.Ok() && result.seen.app_failures[2] == 1 && result.seen.ends_without_begin == 0,
          "A recorded xrEndFrame refusal was not replayed as one application failure:" + Describe(verdict));
    // The same replay judged against a recording without the refusal.
    Plan without = plan;
    without.failed_runtime[2] = 0;
    Check(!Judge(without, result.seen).Ok(), "A failure the recording does not have passed");
}

// Two application threads: the waiting thread's prediction reaches the
// submitting thread's end.
void TestReplayTwoThreads() {
    const Plan plan = BuildPlan(Read(PassThroughTrace({.frames = 16, .wait_thread = true}).Text()));
    ReplayResult result;
    const Verdict verdict = ReplayAndJudge(plan, {}, result);
    Check(verdict.Ok(), "The two-thread replay failed its invariants:" + Describe(verdict));
    Check(result.replayed && result.replayed->ends.size() == 16 && result.seen.waits.size() == 15,
          "The two-thread replay lost calls: " + result.runtime_calls + ", " +
              std::to_string(result.seen.waits.size()) + " waits");
    for (std::size_t frame = 0; frame < 16; ++frame) {
        Check(result.replayed->ends[frame].display_time == kFirstDisplayTime + static_cast<std::int64_t>(frame) * kPeriod,
              "A frame was submitted with another frame's display time");
    }
}

// The same application under Turbo, each pacing mode forced, and then the
// trace the layer itself recorded of that, replayed in the mode it shows.
void TestReplayUnderTurbo(Mode mode, const std::filesystem::path& root) {
    const Plan plan = BuildPlan(Read(PassThroughTrace({.frames = 30}).Text()));
    ReplayResult forced;
    const auto kept = root / (std::string("turbo-") + Name(mode));
    const Verdict forced_verdict = ReplayAndJudge(plan, {.mode = mode, .keep_in = kept}, forced);
    Check(forced_verdict.Ok(),
          std::string("The ") + Name(mode) + " replay failed its invariants:" + Describe(forced_verdict));
    std::uint64_t fabricated = 0;
    for (const AppOp& op : forced.replayed->ops) fabricated += op.fabricated ? 1 : 0;
    Check(fabricated > 20, std::string("Turbo did not answer the application's waits in the ") + Name(mode) +
                               " replay: " + std::to_string(fabricated));
    std::cout << "  " << Name(mode) << ": " << fabricated << " of " << forced.seen.waits.size()
              << " waits answered by Turbo; runtime calls " << forced.runtime_calls.substr(0, 16) << "...\n";

    // What the layer recorded of it is a trace like any other.
    Check(!forced.recorder_files.empty(), "The replay's recorder files were not kept");
    const Trace trace = LoadTrace(forced.recorder_files);
    Check(trace.captures.size() == 1 && trace.stats.malformed == 0 && trace.captures[0].missing == 0,
          "The layer's own recording of a replay did not read as one capture");
    const Recording recorded = Reconstruct(trace.captures[0]);
    const Plan again = BuildPlan(recorded);
    Check(again.blockers.empty() && again.mode == mode && again.threads.size() == 1 &&
              again.ops.size() + again.trimmed_ops == plan.ops.size(),
          std::string("The layer's own recording was not planned as a ") + Name(mode) + " session");
    ReplayResult second;
    const Verdict second_verdict = ReplayAndJudge(again, {}, second);
    Check(second_verdict.Ok(), std::string("The layer's own ") + Name(mode) +
                                   " recording failed its invariants when replayed:" + Describe(second_verdict));
}

int RunSelfTests() {
    const auto root = std::filesystem::temp_directory_path() /
        ("vxr-replay-tests-" + std::to_string(GetCurrentProcessId()));
    std::error_code error;
    std::filesystem::remove_all(root, error);
    std::filesystem::create_directories(root);
    try {
        TestParserLines();
        TestParserReadsTheRecorder(root);
        TestRotation();
        TestRecorderRotation(root);
        TestReconstruction();
        TestVerdict();
        TestReplayPassThrough();
        TestReplayRecordedFailure();
        TestReplayTwoThreads();
        TestReplayUnderTurbo(Mode::kSequenced, root);
        TestReplayUnderTurbo(Mode::kAsync, root);
    } catch (const std::exception& failure) {
        std::cerr << "turbo_replay_tests FAILED: " << failure.what() << '\n';
        return 1;
    }
    depthxr::TurboFrameTestPeer::ReleaseLog(std::filesystem::temp_directory_path() / "vxr-replay-idle.log");
    std::filesystem::remove_all(root, error);
    std::cout << "turbo_replay_tests passed\n";
    return 0;
}

// --- Replaying a file ----------------------------------------------------------------

int Usage() {
    std::cerr << "usage: depthxr_turbo_replay_tests\n"
                 "       depthxr_turbo_replay_tests --replay <file> [<file>...] [options]\n"
                 "  <file>            a flight recorder part (its other part is read with it), a frozen snapshot\n"
                 "                    (.flight-recorder.stall.log, .framegen.log), or a session log\n"
                 "  --capture <n>     which capture to replay when the files hold several (default: the last)\n"
                 "  --mode <m>        pass-through, async or sequenced, instead of the recording's\n"
                 "  --frames <n>      stop after the first n application frames\n"
                 "  --speed <x>       play x times as fast (the layer's own time bounds do not scale)\n"
                 "  --keep <folder>   keep the replay's log and recorder files there\n"
                 "  --parse-only      print what the trace holds and replay nothing\n"
                 "exit code: 0 the invariants held, 1 one failed, 2 the trace could not be replayed\n";
    return 2;
}

int ReplayFiles(int argc, char** argv) {
    std::vector<std::filesystem::path> files;
    std::optional<std::size_t> capture_index, frames;
    ReplayOptions options;
    bool parse_only = false;
    for (int i = 2; i < argc; ++i) {
        const std::string argument = argv[i];
        const auto value = [&]() -> std::string { return i + 1 < argc ? argv[++i] : ""; };
        try {
            if (argument == "--capture") capture_index = std::stoul(value());
            else if (argument == "--frames") frames = std::stoul(value());
            else if (argument == "--speed") options.speed = std::stod(value());
            else if (argument == "--keep") options.keep_in = value();
            else if (argument == "--parse-only") parse_only = true;
            else if (argument == "--mode") {
                const std::string mode = value();
                if (mode == "pass-through") options.mode = Mode::kPassThrough;
                else if (mode == "async") options.mode = Mode::kAsync;
                else if (mode == "sequenced") options.mode = Mode::kSequenced;
                else return Usage();
            } else if (argument.starts_with("--")) {
                return Usage();
            } else {
                for (const auto& file : RecorderFiles(argument)) {
                    if (std::find(files.begin(), files.end(), file) == files.end()) files.push_back(file);
                }
            }
        } catch (const std::exception&) {
            return Usage();
        }
    }
    if (files.empty() || !(options.speed > 0)) return Usage();
    for (const auto& file : files) {
        std::error_code error;
        if (!std::filesystem::is_regular_file(file, error)) {
            std::cerr << "Not a file: " << file.string() << "\n";
            return 2;
        }
        std::cout << "Reading " << file.string() << "\n";
    }
    const Trace trace = LoadTrace(files);
    if (trace.captures.empty()) {
        std::cerr << "No flight recorder events in the files (" << trace.stats.lines << " lines read).\n";
        return 2;
    }
    const std::size_t chosen = capture_index.value_or(trace.captures.size() - 1);
    if (chosen >= trace.captures.size()) {
        std::cerr << "The files hold " << trace.captures.size() << " captures; there is no capture " << chosen << ".\n";
        return 2;
    }
    PrintTrace(trace, chosen);
    const Recording recording = Reconstruct(trace.captures[chosen]);
    PrintRecording("Recording", recording);
    Plan plan = BuildPlan(recording);
    if (!plan.blockers.empty()) {
        for (const std::string& blocker : plan.blockers) std::cerr << "Cannot replay: " << blocker << ".\n";
        return 2;
    }
    if (frames) Truncate(plan, *frames);
    PrintPlan(plan);
    if (parse_only) return 0;
    std::cout.flush();
    const ReplayResult result = RunReplay(plan, options);
    const Verdict verdict = Judge(plan, result.seen);
    if (result.replayed) PrintRecording("Replayed", *result.replayed);
    PrintResult(plan, result, verdict);
    std::cout.flush();
    // Threads left inside the layer cannot be joined: leave without unwinding.
    if (result.threads_abandoned) std::_Exit(1);
    return verdict.Ok() ? 0 : 1;
}

} // namespace

int main(int argc, char** argv) {
    if (argc == 1) return RunSelfTests();
    if (std::string(argv[1]) == "--replay") return ReplayFiles(argc, argv);
    return Usage();
}
