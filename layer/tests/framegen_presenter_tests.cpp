// Frame Generation pacing against a fake runtime and a fake GPU backend:
// runtime call order, display times, the overlap gate and frame demotion,
// output image ownership, capture at release, failure handling, automatic
// retry and the in-session toggle, threaded presentation against a runtime
// that paces its waits, Dynamic standing by and its benefit guard, and
// GPU-aware pacing against a simulated GPU timeline. No graphics device is
// needed.

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "depthxr/framegen_presenter.h"
#include "depthxr/logger.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <exception>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <cmath>
#include <limits>
#include <cstdlib>
#include <iostream>
#include <iterator>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

using namespace depthxr;
using namespace std::chrono_literals;

namespace {

void Check(bool ok, const std::string& why) {
    if (!ok) {
        std::cerr << "FAILED: " << why << std::endl;
        // Without running destructors: the presenter thread may still be using the fakes' globals, and
        // tearing them down under it crashed the run instead of failing it.
        std::_Exit(1);
    }
}

constexpr XrDuration kPeriod = 11'111'111;
constexpr std::int64_t kFormat = 29;      // DXGI_FORMAT_R8G8B8A8_UNORM_SRGB
constexpr std::int64_t kFloatFormat = 10; // DXGI_FORMAT_R16G16B16A16_FLOAT

// --- fake swapchain dispatch --------------------------------------------------

struct SwapchainImages {
    std::deque<std::uint32_t> acquired; // FIFO, like OpenXR
    int waited{0};
    std::uint32_t cursor{0};
};

std::mutex g_xr_mutex;
std::uint64_t g_next_handle = 0x1000;
std::map<XrSwapchain, SwapchainImages> g_images;
int g_creates = 0;
std::vector<XrSwapchain> g_destroyed; // swapchains the layer destroyed
int g_wait_timeouts = 0; // number of upcoming output waits that time out
int g_wait_timeouts_on_create = 0; // g_wait_timeouts once the next output swapchain is made
std::function<XrResult(XrSwapchain, XrDuration)> g_output_wait;
std::function<XrResult(XrSwapchain)> g_output_release;
std::function<void(XrSwapchain)> g_output_destroy; // each swapchain the layer destroys, under g_xr_mutex
// Each output image wait takes this long (the runtime slow to hand images
// back): the presenter thread writes its refresh that much later.
std::atomic<std::chrono::microseconds> g_wait_image_delay{std::chrono::microseconds(0)};
bool g_release_violation = false;
std::map<XrSwapchain, int> g_releases; // images released per swapchain
// What the fake GPU drew into output images, as the eye position (x) the
// image was generated for: written ones in acquisition order, and the
// newest released one, which the runtime shows (NaN: released unwritten).
std::map<XrSwapchain, std::deque<float>> g_written;
std::map<XrSwapchain, float> g_shown;
std::vector<std::pair<std::uint32_t, std::uint32_t>> g_create_sizes; // each output swapchain's width and height

void SleepPrecise(std::chrono::steady_clock::time_point deadline); // below

XrResult XRAPI_PTR Formats(XrSession, std::uint32_t capacity, std::uint32_t* count, std::int64_t* formats) {
    *count = 1;
    if (capacity) formats[0] = kFormat;
    return XR_SUCCESS;
}
XrResult XRAPI_PTR Create(XrSession, const XrSwapchainCreateInfo* info, XrSwapchain* swapchain) {
    std::scoped_lock lock(g_xr_mutex);
    *swapchain = reinterpret_cast<XrSwapchain>(++g_next_handle);
    ++g_creates;
    g_create_sizes.push_back({info->width, info->height});
    if (g_wait_timeouts_on_create) {
        g_wait_timeouts = g_wait_timeouts_on_create;
        g_wait_timeouts_on_create = 0;
    }
    return XR_SUCCESS;
}
XrResult XRAPI_PTR Destroy(XrSwapchain swapchain) {
    std::scoped_lock lock(g_xr_mutex);
    if (g_output_destroy) g_output_destroy(swapchain);
    g_images.erase(swapchain);
    g_destroyed.push_back(swapchain);
    return XR_SUCCESS;
}
XrResult XRAPI_PTR Images(XrSwapchain, std::uint32_t, std::uint32_t* count, XrSwapchainImageBaseHeader*) {
    *count = 3;
    return XR_SUCCESS;
}
XrResult XRAPI_PTR Acquire(XrSwapchain swapchain, const XrSwapchainImageAcquireInfo*, std::uint32_t* index) {
    std::scoped_lock lock(g_xr_mutex);
    auto& images = g_images[swapchain];
    *index = images.cursor++ % 3;
    images.acquired.push_back(*index);
    return XR_SUCCESS;
}
XrResult XRAPI_PTR WaitImage(XrSwapchain swapchain, const XrSwapchainImageWaitInfo* info) {
    if (const std::chrono::microseconds delay = g_wait_image_delay.load(); delay.count() > 0) {
        SleepPrecise(std::chrono::steady_clock::now() + delay);
    }
    std::scoped_lock lock(g_xr_mutex);
    if (g_output_wait) {
        const XrResult result = g_output_wait(swapchain, info->timeout);
        if (result != XR_SUCCESS) return result;
    }
    if (g_wait_timeouts > 0) {
        --g_wait_timeouts;
        return XR_TIMEOUT_EXPIRED;
    }
    ++g_images[swapchain].waited;
    return XR_SUCCESS;
}
XrResult XRAPI_PTR Release(XrSwapchain swapchain, const XrSwapchainImageReleaseInfo*) {
    std::scoped_lock lock(g_xr_mutex);
    auto& images = g_images[swapchain];
    // Only the oldest acquired image that has been waited may be released.
    if (images.acquired.empty() || images.waited == 0) {
        g_release_violation = true;
        return XR_ERROR_CALL_ORDER_INVALID;
    }
    if (g_output_release) {
        const XrResult result = g_output_release(swapchain);
        if (XR_FAILED(result)) return result;
    }
    images.acquired.pop_front();
    --images.waited;
    ++g_releases[swapchain];
    auto& written = g_written[swapchain];
    g_shown[swapchain] = written.empty() ? std::numeric_limits<float>::quiet_NaN() : written.front();
    if (!written.empty()) written.pop_front();
    return XR_SUCCESS;
}

// Sleeps to a deadline with sub-millisecond precision.
void SleepPrecise(std::chrono::steady_clock::time_point deadline) {
    static thread_local HANDLE timer =
        CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    const auto remaining = deadline - std::chrono::steady_clock::now();
    if (remaining <= std::chrono::steady_clock::duration::zero()) return;
    LARGE_INTEGER due{};
    due.QuadPart = -std::max<long long>(1, std::chrono::duration_cast<std::chrono::nanoseconds>(remaining).count() / 100);
    if (timer && SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) {
        WaitForSingleObject(timer, 1000);
    } else {
        std::this_thread::sleep_until(deadline);
    }
}

// --- fake view locate (the eye probe, VECTORXR_FRAMEGEN_SYNTH_EYE_PROBE) ---------

// Each xrLocateViews the presenter made: the time and space asked, the view
// configuration and the room given for views, the calling thread, and
// whether the presenter's own lock was free during the call (checked on the
// first few calls).
struct LocateCall {
    XrTime time{0};
    XrSpace space{XR_NULL_HANDLE};
    XrViewConfigurationType configuration{};
    std::uint32_t capacity{0};
    DWORD thread{0};
    bool presenter_free{true};
};

// The runtime's answer: the first eye where App::End renders it at the time
// asked (x = speed * (t - 1 s)), `offset_y` meters off that path, the other
// views each 5 mm further up, with `flags`; `frozen`, the same position
// whatever time is asked; `result`, a failure instead; `sleep_us`, that long
// first. Asked for another view configuration than the session's
// (`configuration`), it fails as OpenXR says; quad views have four views.
struct FakeLocate {
    std::mutex mutex;
    std::vector<LocateCall> calls;
    XrViewConfigurationType configuration{XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO};
    double speed{0.0};
    float offset_y{0.0f};
    XrViewStateFlags flags{XR_VIEW_STATE_ORIENTATION_VALID_BIT | XR_VIEW_STATE_POSITION_VALID_BIT |
                           XR_VIEW_STATE_ORIENTATION_TRACKED_BIT | XR_VIEW_STATE_POSITION_TRACKED_BIT};
    bool frozen{false};
    XrResult result{XR_SUCCESS};
    int sleep_us{0};
    bool check_lock{true}; // the presenter's lock checked free on the first calls
    const FrameGenPresenter* presenter{nullptr};
};
FakeLocate g_locate;

XrResult XRAPI_PTR LocateViews(XrSession, const XrViewLocateInfo* info, XrViewState* state, std::uint32_t capacity,
                               std::uint32_t* count, XrView* views) {
    LocateCall call{info->displayTime, info->space, info->viewConfigurationType, capacity, GetCurrentThreadId(), true};
    const FrameGenPresenter* presenter = nullptr;
    {
        std::scoped_lock lock(g_locate.mutex);
        if (g_locate.check_lock && g_locate.calls.size() < 3) presenter = g_locate.presenter;
    }
    if (presenter) {
        // Another thread takes the presenter's lock (Status): held over this
        // call, it would not get it.
        auto taken = std::make_shared<std::atomic<bool>>(false);
        std::thread([presenter, taken] {
            (void)presenter->Status();
            *taken = true;
        }).detach();
        const auto until = std::chrono::steady_clock::now() + 300ms;
        // Spun, not slept (a sleep rounds up to the timer's resolution). The
        // game's thread may hold the lock meanwhile: these calls may come out
        // slow (the tests allow it).
        while (!*taken && std::chrono::steady_clock::now() < until) std::this_thread::yield();
        call.presenter_free = *taken;
    }
    std::unique_lock lock(g_locate.mutex);
    g_locate.calls.push_back(call);
    const int sleep_us = g_locate.sleep_us;
    const XrResult result = g_locate.result;
    const double speed = g_locate.speed;
    const float offset_y = g_locate.offset_y;
    const XrViewStateFlags flags = g_locate.flags;
    const bool frozen = g_locate.frozen;
    const XrViewConfigurationType configuration = g_locate.configuration;
    lock.unlock();
    if (sleep_us) SleepPrecise(std::chrono::steady_clock::now() + std::chrono::microseconds(sleep_us));
    if (XR_FAILED(result)) return result;
    if (info->viewConfigurationType != configuration) return XR_ERROR_VALIDATION_FAILURE;
    const std::uint32_t needed = configuration == XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO_WITH_FOVEATED_INSET ? 4 : 2;
    *count = needed;
    if (capacity < needed) return capacity ? XR_ERROR_SIZE_INSUFFICIENT : XR_SUCCESS;
    const double x = frozen ? 0.25 : speed * static_cast<double>(info->displayTime - 1'000'000'000) * 1e-9;
    for (std::uint32_t i = 0; i < needed; ++i) {
        views[i].pose = {{0.0f, 0.0f, 0.0f, 1.0f}, {static_cast<float>(x), offset_y + 0.005f * static_cast<float>(i), 0.0f}};
        views[i].fov = {-0.8f, 0.8f, 0.8f, -0.8f};
    }
    state->viewStateFlags = flags;
    return XR_SUCCESS;
}

// --- fake GPU -------------------------------------------------------------------

using TimePoint = std::chrono::steady_clock::time_point;

struct GpuLog {
    std::atomic<int> executes{0};
    std::atomic<int> captures{0};
    int wait_idles{0};
    bool idle_fails{false}; // WaitIdle reports GPU work that did not finish
    bool fail{false};
    // A failure frees every view's history, as the Direct3D 12 backend's
    // failed recording does (its views are rebuilt).
    bool fail_frees{false};
    bool uncaptured{false}; // views not captured at release: nothing generated
    bool threaded{false};
    bool hardware_available{true}; // the fake can model hardware unless explicitly unavailable
    bool depth{false};
    std::atomic<bool> memory_pressure{false}; // process video memory near its budget
    // Process video memory as a session's would be: with `memory_game` set,
    // usage is the game's own plus the history the views hold (each view's
    // ring, a slot an image and a half), out of `memory_budget`. The game's
    // share may change mid-test (a game whose video memory grows over a
    // long session).
    std::atomic<std::uint64_t> memory_game{0};
    std::atomic<std::uint64_t> memory_budget{0};
    std::atomic<std::uint64_t> history_bytes{0};
    // Executes that replaced a view's history images (another ring, size,
    // format or output kind; a view's first set up too), and the ring the
    // latest canvas analysis used.
    std::atomic<int> history_replacements{0};
    std::atomic<int> canvas_ring{0};
    std::atomic<int> working_memory_queries{0}; // WorkingMemoryBytes calls
    std::atomic<int> depth_captures{0};
    // Engine motion vectors (SupportsEngineMotion): each CaptureMotion
    // call's jobs, in order. With engine_unready no capture job is
    // resampled (as by a backend not set up for them), their census taken.
    bool engine{false};
    bool engine_unready{false};
    // Stage 6: each Execute whose views all ask for their vectors' evidence
    // is a frame judged (FrameGenEngineValidation::frames, as EngineStatus
    // reports it), held back while `verdicts_held` (held and lead_held),
    // held back as Lead judges it alone while `lead_verdicts_held` (lead_held:
    // the vectors good enough for Assist's test, not for Lead's), and led
    // where it runs at kLead (FrameGenExecuteResult::lead).
    std::atomic<bool> verdicts_held{false};
    std::atomic<bool> lead_verdicts_held{false};
    std::atomic<std::uint64_t> verdict_frames{0};
    std::atomic<std::uint64_t> verdicts_held_back{0};
    std::atomic<std::uint64_t> lead_verdicts_held_back{0};
    std::atomic<bool> engine_disabled{false}; // the validator disabled the vectors (EngineStatus)
    // Stage 7: such frames from Assist had the vectors merged into every
    // view (FrameGenExecuteResult::merged) while `merged`; the view whose
    // depth is never used (FrameGenExecuteResult::depth; -1: none).
    std::atomic<bool> merged{false};
    std::atomic<int> depthless_view{-1};
    std::mutex motion_mutex;
    std::vector<std::vector<FrameGenMotionJob>> motion_calls;
    // The color captures made before each call (`captures` then).
    std::vector<int> motion_captures;
    // Censuses EngineStatus hands out (those past the caller's sequence), and
    // the convention SetEnginePrior was given (stage 9).
    std::vector<FrameGenEngineCensus> census;
    std::optional<FrameGenEngineConvention> prior;
    // Calls at a frame's end, or at a depth release (early).
    int MotionCalls(bool early) {
        std::scoped_lock lock(motion_mutex);
        return static_cast<int>(std::count_if(motion_calls.begin(), motion_calls.end(), [&](const auto& jobs) {
            return !jobs.empty() && jobs.front().early == early;
        }));
    }
    std::vector<FrameGenViewSubmission> last;
    FrameGenImage last_capture;
    FrameGenTuning tuning;
    // Just-in-time synthesis (SupportsJustInTime): frames written one at a
    // time (analyzed frame, mode, fraction, when), in order.
    bool jit{false};
    std::atomic<int> analyzes{0};
    struct Synthesis {
        std::uint64_t frame{0};
        FrameGenSynthesisMode mode{FrameGenSynthesisMode::kInterpolate};
        float fraction{1.0f};
        TimePoint at{};
    };
    std::mutex syntheses_mutex;
    std::vector<Synthesis> syntheses;
    // The output images each Synthesize was given (under syntheses_mutex).
    std::vector<std::vector<FrameGenImage>> synthesis_outputs;
    // Edge fill (SupportsEdgeFill): the backend fills output images' margins.
    bool edge_fill{false};
    // EdgesFilled: false as when the backend copies frames in (margins not drawn).
    std::atomic<bool> edges_filled{true};
    std::atomic<int> synthesis_failures{0};
    // SynthesizeStale: supported, written, and asked of a motion frame that
    // was not the frame's previous one or not measured yet.
    std::atomic<bool> stale{false};
    std::atomic<int> stale_writes{0};
    std::atomic<int> stale_wrong_motion{0};
    // Quad views (SupportsComposition): frames composed per eye from their
    // views (under syntheses_mutex), with the composition each analysis was
    // measured with (FrameGenTuning::composition) by analyzed frame.
    bool composition{false};
    std::atomic<bool> compose_fail{false}; // SynthesizeComposed fails
    std::atomic<int> compose_failures{0};
    std::atomic<int> compose_calls{0}; // SynthesizeComposed called at all
    // SynthesizeComposed sleeps this long the first time it writes into an
    // output image (the real backend allocates its compose targets then,
    // under the caller's GPU lock).
    std::chrono::microseconds compose_first_delay{0};
    struct Composed {
        std::uint64_t frame{0};
        FrameGenSynthesisMode mode{FrameGenSynthesisMode::kInterpolate};
        float fraction{1.0f};
        FrameGenComposition composition;
        std::vector<XrSwapchain> outputs;
    };
    std::vector<Composed> composed;
    std::map<std::uint64_t, FrameGenComposition> analysis_compositions;
    std::atomic<int> composed_analyses{0};
    // Views are set up by an Execute whose views were not captured at their
    // release, as Direct3D 12's are: until then a view's captures fail, and
    // an Execute for another ring size (FrameGenHistoryRing) sets them up
    // again.
    bool setup_views{false};
    std::atomic<int> setups{0};
    // Not 0: the history ring quad views' analyses get instead of
    // FrameGenHistoryRing's (what a shallower ring would do).
    std::uint8_t quad_ring{0};

    // The GPU timeline, zero by default (everything has run at once). A
    // released image is captured `capture_lag` after its release, or, with
    // `game_gpu`, once its game frame has run: each game frame (GameFrame)
    // takes that long after the one before, and with `frames_ahead` the game
    // is held while that many of its frames are queued (a driver's frame
    // latency). Motion is measured `measure_lag` after the newest capture an
    // analysis waits for (`ofa` of it on the optical flow hardware, one
    // analysis at a time). `hold_captures`: no capture ever reports done.
    std::chrono::microseconds capture_lag{0};
    std::chrono::microseconds game_gpu{0};
    int frames_ahead{0};
    std::chrono::microseconds measure_lag{0};
    std::chrono::microseconds ofa{0};
    std::atomic<bool> hold_captures{false};
    // Frames written while their real frame was not captured, and moved
    // frames written before their motion was measured: neither may happen.
    std::atomic<int> uncaptured_writes{0};
    std::atomic<int> unmeasured_moves{0};
    // Writes refused because newer captures replaced the images they needed
    // in a view's history ring (FrameGenGpu::Writable said so beforehand).
    std::atomic<int> ring_refusals{0};
    // Let the game analyze another frame before the next attempted JIT write.
    std::atomic<bool> hold_outputs{false};
    // Analyses whose source images were not captured at their release.
    std::atomic<int> execute_uncaptured{0};
    // Game waits held for the GPU: (mark, the newest begun frame's mark
    // then, as the test's App recorded it), and how many timed out.
    std::mutex waits_mutex;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> capture_waits;
    std::atomic<int> capture_wait_timeouts{0};
    std::atomic<std::uint64_t> newest_begin_mark{0};
    // Captures from release to done (game frame timeline), and the most game
    // frames queued on the GPU at once.
    std::atomic<int> max_queued{0};
    std::mutex timeline_mutex;
    TimePoint gpu_free{};
    std::deque<TimePoint> queued; // game frames not done yet
    TimePoint newest_done{};      // the newest game frame's
    double capture_latency_sum_ms{0.0};
    int capture_latency_count{0};

    // The game submits a frame's GPU work: call before its views release.
    void GameFrame() {
        if (game_gpu.count() == 0) return;
        std::unique_lock lock(timeline_mutex);
        for (;;) {
            const auto now = std::chrono::steady_clock::now();
            while (!queued.empty() && queued.front() <= now) queued.pop_front();
            if (frames_ahead <= 0 || static_cast<int>(queued.size()) < frames_ahead) break;
            const TimePoint until = queued.front();
            lock.unlock();
            SleepPrecise(until);
            lock.lock();
        }
        const auto now = std::chrono::steady_clock::now();
        gpu_free = std::max(now, gpu_free) + game_gpu;
        queued.push_back(gpu_free);
        newest_done = gpu_free;
        max_queued = std::max<int>(max_queued, static_cast<int>(queued.size()));
    }

    double MeanCaptureLatencyMs() {
        std::scoped_lock lock(timeline_mutex);
        return capture_latency_count ? capture_latency_sum_ms / capture_latency_count : 0.0;
    }
};

class FakeGpu final : public FrameGenGpu {
  public:
    explicit FakeGpu(GpuLog* log) : log_(log) {}
    const char* Name() const override { return "Fake"; }
    bool SupportsEdgeFill() const override { return log_->edge_fill; }
    bool EdgesFilled() const override { return log_->edges_filled; }
    std::string HardwareFlowStatus() const override {
        return log_->hardware_available ? "active" : "fake GPU has no optical flow hardware";
    }
    std::optional<FrameGenOutputKind> Classify(std::int64_t format) const override {
        if (format == kFormat) return FrameGenOutputKind::kSrgb8;
        if (format == kFloatFormat) return FrameGenOutputKind::kFloat16;
        return std::nullopt;
    }
    std::vector<std::int64_t> OutputFormats(FrameGenOutputKind kind) const override {
        return {kind == FrameGenOutputKind::kFloat16 ? kFloatFormat : kFormat};
    }
    XrSwapchainUsageFlags RequiredSourceUsage() const override { return XR_SWAPCHAIN_USAGE_TRANSFER_SRC_BIT; }
    XrSwapchainUsageFlags OutputUsage() const override {
        return XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
    }
    bool Track(XrSwapchain, PFN_xrEnumerateSwapchainImages, std::string&) override { return true; }
    void Forget(XrSwapchain) override {}
    bool Capture(std::size_t view, const FrameGenImage& source, const FrameGenViewRequest& request, FrameGenFlowQuality,
                 std::string& error) override {
        if (log_->setup_views) {
            std::scoped_lock lock(marks_mutex_);
            const auto it = set_up_.find(view);
            if (it == set_up_.end() || it->second.extent.width != request.extent.width ||
                it->second.extent.height != request.extent.height) {
                error.clear(); // not set up for this region yet
                return false;
            }
        }
        ++log_->captures;
        log_->last_capture = source;
        {
            // The view's history ring, as the real backend keeps it: the
            // capture writes the slot its next analysis calls its newest, and
            // frames analyzed from what that slot held cannot be written from
            // it any more.
            std::scoped_lock lock(ring_mutex_);
            Ring& ring = rings_[view];
            ++ring.generation[ring.newest];
        }
        const TimePoint now = std::chrono::steady_clock::now();
        TimePoint done = now + log_->capture_lag;
        if (log_->game_gpu.count()) {
            std::scoped_lock lock(log_->timeline_mutex);
            done = std::max(now, log_->newest_done);
            log_->capture_latency_sum_ms += std::chrono::duration<double, std::milli>(done - now).count();
            ++log_->capture_latency_count;
        }
        std::scoped_lock lock(marks_mutex_);
        marks_.push_back({++mark_, done});
        while (marks_.size() > 256) marks_.pop_front();
        captured_[view] = {source.swapchain, source.image_index};
        return true;
    }
    std::uint64_t CaptureMark() const override {
        std::scoped_lock lock(marks_mutex_);
        return mark_;
    }
    bool CaptureReached(std::uint64_t mark) const override {
        return !log_->hold_captures && std::chrono::steady_clock::now() >= MarkDone(mark);
    }
    bool WaitCapture(std::uint64_t mark, std::chrono::milliseconds timeout) const override {
        {
            std::scoped_lock lock(log_->waits_mutex);
            log_->capture_waits.push_back({mark, log_->newest_begin_mark.load()});
        }
        const TimePoint deadline = std::chrono::steady_clock::now() + timeout;
        const TimePoint done = MarkDone(mark);
        if (log_->hold_captures || done > deadline) {
            SleepPrecise(deadline);
            ++log_->capture_wait_timeouts;
            return false;
        }
        SleepPrecise(done);
        return true;
    }
    std::vector<FrameGenAnalysisTiming> TakeTimings() override {
        const TimePoint now = std::chrono::steady_clock::now();
        std::vector<FrameGenAnalysisTiming> finished;
        while (!timings_.empty() && timings_.front().end <= now) {
            finished.push_back(timings_.front());
            timings_.pop_front();
        }
        return finished;
    }
    bool Execute(const std::vector<FrameGenViewSubmission>& views, const FrameGenTuning& tuning,
                 FrameGenExecuteResult& result, std::string& error) override {
        ++log_->executes;
        log_->last = views;
        log_->tuning = tuning;
        result.submission = ++submission_;
        // The views' history ring, as the real backend sizes it.
        const std::uint8_t ring_size =
            tuning.analyze_only && tuning.composition && log_->quad_ring ? log_->quad_ring : FrameGenHistoryRing(tuning);
        // The newest capture is when the analysis can start; its views were
        // captured at their release, or are read too late.
        TimePoint captured_at = std::chrono::steady_clock::now();
        bool uncaptured = false;
        {
            std::scoped_lock lock(marks_mutex_);
            if (!marks_.empty()) captured_at = std::max(captured_at, marks_.back().done);
            for (std::size_t i = 0; i < views.size(); ++i) {
                const auto it = captured_.find(i);
                // A view set up for another ring is set up anew: the real
                // backend replaces the images its captures went into.
                const auto set_up = set_up_.find(i);
                if (it == captured_.end() || it->second.first != views[i].source.swapchain ||
                    it->second.second != views[i].source.image_index ||
                    (log_->setup_views && (set_up == set_up_.end() || set_up->second.ring != ring_size))) {
                    ++log_->execute_uncaptured;
                    uncaptured = true;
                    break;
                }
            }
            if (uncaptured && log_->setup_views) {
                // Set up for these regions: the next releases are captured.
                for (std::size_t i = 0; i < views.size(); ++i) set_up_[i] = {views[i].request.extent, ring_size};
                captured_.clear();
                ++log_->setups;
                result.uncaptured = true;
                error = "not captured";
                return false;
            }
        }
        if (log_->fail) {
            if (log_->fail_frees) {
                history_.clear();
                log_->history_bytes = 0;
                std::scoped_lock lock(ring_mutex_);
                rings_.clear();
            }
            error = "fake GPU failure";
            return false;
        }
        if (log_->uncaptured) {
            result.uncaptured = true;
            error = "not captured";
            return false;
        }
        history_.resize(views.size());
        result.synthesized.clear();
        result.depth.clear();
        if (tuning.engine_mode >= FrameGenEngineMode::kObserve && !views.empty() &&
            std::all_of(views.begin(), views.end(),
                        [](const FrameGenViewSubmission& view) { return view.request.engine_motion; })) {
            ++log_->verdict_frames;
            log_->verdicts_held_back += log_->verdicts_held ? 1 : 0;
            log_->lead_verdicts_held_back += log_->verdicts_held || log_->lead_verdicts_held ? 1 : 0;
            result.lead = tuning.engine_mode == FrameGenEngineMode::kLead;
            result.merged.assign(views.size(), log_->merged && tuning.engine_mode >= FrameGenEngineMode::kAssist);
        }
        Analyzed analyzed;
        std::uint64_t held_bytes = 0;
        for (std::size_t i = 0; i < views.size(); ++i) {
            if (history_[i].Configure(views[i].request.extent, views[i].source.format, views[i].request.output, 3,
                                      ring_size) &
                FrameGenHistoryState::kAll) {
                ++log_->history_replacements;
            }
            // As the presenter estimates a slot (an image and a half per view).
            held_bytes += std::uint64_t{ring_size} * views[i].request.extent.width * views[i].request.extent.height * 6;
            const bool synthesized = history_[i].Effective(views[i].request).synthesize;
            history_[i].Commit(synthesized);
            result.synthesized.push_back(synthesized);
            result.depth.push_back(synthesized && views[i].request.depth && log_->depth &&
                                   static_cast<int>(i) != log_->depthless_view);
            Analyzed::View kept{views[i].request.newest.position[0],
                                result.depth.back() ? views[i].request.shift[0] : 0.0f, synthesized};
            {
                // Its newest images are the slot just captured into, its
                // previous ones the slot before; the next capture takes the
                // slot after.
                std::scoped_lock lock(ring_mutex_);
                Ring& ring = rings_[i];
                if (ring.size != ring_size) {
                    // Made anew for another ring size: nothing analyzed
                    // before is written from it.
                    for (auto& generation : ring.generation) ++generation;
                    ring.size = ring_size;
                    ring.newest = 0;
                }
                kept.newest = ring.newest;
                kept.previous = static_cast<std::uint8_t>((ring.newest + ring_size - 1) % ring_size);
                kept.newest_generation = ring.generation[kept.newest];
                kept.previous_generation = ring.generation[kept.previous];
                ring.newest = static_cast<std::uint8_t>((ring.newest + 1) % ring_size);
            }
            if (tuning.analyze_only) {
                // Kept for Synthesize: where the eye is and how it moves.
                analyzed.views.push_back(kept);
                continue;
            }
            // Each output shows the scene from the eye position of its time.
            std::scoped_lock lock(g_xr_mutex);
            for (std::size_t j = 0; j < views[i].outputs.size(); ++j) {
                const float fraction = tuning.fractions[j];
                const float time = tuning.mode == FrameGenSynthesisMode::kExtrapolate ? fraction : 1.0f - fraction;
                g_written[views[i].outputs[j].swapchain].push_back(
                    views[i].request.newest.position[0] + (result.depth.back() ? time * views[i].request.shift[0] : 0.0f));
            }
        }
        log_->history_bytes = held_bytes;
        if (tuning.analyze_only && !tuning.composition) log_->canvas_ring = ring_size;
        if (tuning.analyze_only) {
            ++log_->analyzes;
            analyzed.id = next_frame_++;
            // On the optical flow hardware one analysis at a time, then the
            // rest of the measurement.
            const TimePoint start = std::max(captured_at, ofa_free_);
            const TimePoint hardware_end = start + log_->ofa;
            ofa_free_ = hardware_end;
            analyzed.captured_at = captured_at;
            analyzed.measured_at = hardware_end + log_->measure_lag;
            FrameGenAnalysisTiming timing;
            timing.submission = result.submission;
            timing.capture_end = captured_at;
            timing.start = start;
            if (log_->ofa.count()) {
                timing.hardware_start = start;
                timing.hardware_end = hardware_end;
            }
            timing.end = analyzed.measured_at;
            timings_.push_back(timing);
            result.frame = analyzed.id;
            if (tuning.composition) {
                ++log_->composed_analyses;
                std::scoped_lock lock(log_->syntheses_mutex);
                log_->analysis_compositions[analyzed.id] = *tuning.composition;
            }
            std::scoped_lock lock(analyzed_mutex_);
            analyzed_.push_back(analyzed);
            while (analyzed_.size() > ring_size) analyzed_.pop_front();
        }
        return true;
    }
    bool SupportsJustInTime() const override { return log_->jit; }
    bool Captured(std::uint64_t frame) const override {
        std::scoped_lock lock(analyzed_mutex_);
        const auto it = std::find_if(analyzed_.begin(), analyzed_.end(), [&](const Analyzed& a) { return a.id == frame; });
        return it == analyzed_.end() || std::chrono::steady_clock::now() >= it->captured_at;
    }
    bool Measured(std::uint64_t frame) const override {
        std::scoped_lock lock(analyzed_mutex_);
        const auto it = std::find_if(analyzed_.begin(), analyzed_.end(), [&](const Analyzed& a) { return a.id == frame; });
        return it == analyzed_.end() || std::chrono::steady_clock::now() >= it->measured_at;
    }
    bool Writable(std::uint64_t frame, bool exact) const override {
        if (log_->hold_outputs) return false;
        std::scoped_lock lock(analyzed_mutex_);
        const auto it = std::find_if(analyzed_.begin(), analyzed_.end(), [&](const Analyzed& a) { return a.id == frame; });
        return it != analyzed_.end() && WritableLocked(*it, exact);
    }
    bool Synthesize(std::uint64_t frame, FrameGenSynthesisMode mode, float fraction, const std::vector<FrameGenImage>& outputs,
                    std::string& error) override {
        Analyzed analyzed;
        const TimePoint now = std::chrono::steady_clock::now();
        {
            std::scoped_lock lock(analyzed_mutex_);
            const auto it = std::find_if(analyzed_.begin(), analyzed_.end(), [&](const Analyzed& a) { return a.id == frame; });
            if (it == analyzed_.end() || outputs.size() < it->views.size()) {
                ++log_->synthesis_failures;
                error = "the real frame is no longer kept";
                return false;
            }
            const bool moved = mode == FrameGenSynthesisMode::kExtrapolate ? fraction > 0.0f : fraction < 1.0f;
            if (!WritableLocked(*it, !moved)) {
                ++log_->ring_refusals;
                ++log_->synthesis_failures;
                error = "the real frame's images were replaced by newer ones";
                return false;
            }
            if (now < it->captured_at) {
                ++log_->uncaptured_writes;
            } else if (moved && now < it->measured_at) {
                ++log_->unmeasured_moves;
            }
            analyzed = *it;
        }
        {
            std::scoped_lock lock(log_->syntheses_mutex);
            log_->syntheses.push_back({frame, mode, fraction, now});
            log_->synthesis_outputs.push_back(outputs);
        }
        // Seen from the eye's position at the frame's time, as the presenter
        // places the views (where depth is used).
        const float eye_time = mode == FrameGenSynthesisMode::kExtrapolate ? fraction : fraction - 1.0f;
        std::scoped_lock lock(g_xr_mutex);
        for (std::size_t i = 0; i < analyzed.views.size(); ++i) {
            const auto& view = analyzed.views[i];
            g_written[outputs[i].swapchain].push_back(view.x + (view.synthesized ? eye_time * view.shift : 0.0f));
        }
        return true;
    }
    bool SynthesizeStale(std::uint64_t frame, std::uint64_t motion, float fraction,
                         const std::vector<FrameGenImage>& outputs, std::string& error) override {
        if (!log_->stale) {
            error = "the fake backend does not move frames by older motion";
            return false;
        }
        Analyzed analyzed;
        const TimePoint now = std::chrono::steady_clock::now();
        {
            std::scoped_lock lock(analyzed_mutex_);
            const auto it = std::find_if(analyzed_.begin(), analyzed_.end(), [&](const Analyzed& a) { return a.id == frame; });
            const auto before =
                std::find_if(analyzed_.begin(), analyzed_.end(), [&](const Analyzed& a) { return a.id == motion; });
            if (it == analyzed_.end() || before == analyzed_.end() || outputs.size() < it->views.size() ||
                !WritableLocked(*it, false) || !WritableLocked(*before, true)) {
                ++log_->synthesis_failures;
                error = "the real frame or the one before it is no longer kept";
                return false;
            }
            if (now < it->captured_at) {
                ++log_->uncaptured_writes;
            }
            // Ids follow analysis order: the frame's previous is the id before.
            if (motion + 1 != frame || now < before->measured_at) {
                ++log_->stale_wrong_motion;
            }
            analyzed = *it;
        }
        {
            std::scoped_lock lock(log_->syntheses_mutex);
            log_->syntheses.push_back({frame, FrameGenSynthesisMode::kExtrapolate, fraction, now});
        }
        ++log_->stale_writes;
        // No eye shift: seen from the real frame's own eye position.
        std::scoped_lock lock(g_xr_mutex);
        for (std::size_t i = 0; i < analyzed.views.size(); ++i) {
            g_written[outputs[i].swapchain].push_back(analyzed.views[i].x);
        }
        return true;
    }
    bool SupportsComposition() const override { return log_->composition; }
    // Each eye's output shows its periphery view's frame, from where that
    // view's eye is at the frame's time (as Synthesize's outputs do).
    bool SynthesizeComposed(std::uint64_t frame, FrameGenSynthesisMode mode, float fraction,
                            const FrameGenComposition& composition, const std::vector<FrameGenImage>& outputs,
                            std::string& error) override {
        ++log_->compose_calls;
        if (log_->compose_fail) {
            ++log_->compose_failures;
            error = "fake compose failure";
            return false;
        }
        if (log_->compose_first_delay.count()) {
            bool first = false;
            for (const FrameGenImage& output : outputs) first = composed_into_.insert(output.swapchain).second || first;
            if (first) SleepPrecise(std::chrono::steady_clock::now() + log_->compose_first_delay);
        }
        Analyzed analyzed;
        const TimePoint now = std::chrono::steady_clock::now();
        {
            std::scoped_lock lock(analyzed_mutex_);
            const auto it = std::find_if(analyzed_.begin(), analyzed_.end(), [&](const Analyzed& a) { return a.id == frame; });
            bool views_known = it != analyzed_.end() && outputs.size() >= composition.eyes.size();
            for (const FrameGenComposeEye& eye : composition.eyes) {
                views_known = views_known && eye.peripheral < it->views.size() && eye.focus < it->views.size();
            }
            if (!views_known) {
                ++log_->synthesis_failures;
                error = "the real frame is no longer kept";
                return false;
            }
            const bool moved = mode == FrameGenSynthesisMode::kExtrapolate ? fraction > 0.0f : fraction < 1.0f;
            if (!WritableLocked(*it, !moved)) {
                ++log_->ring_refusals;
                ++log_->synthesis_failures;
                error = "the real frame's images were replaced by newer ones";
                return false;
            }
            if (now < it->captured_at) {
                ++log_->uncaptured_writes;
            } else if (moved && now < it->measured_at) {
                ++log_->unmeasured_moves;
            }
            analyzed = *it;
        }
        {
            std::scoped_lock lock(log_->syntheses_mutex);
            log_->syntheses.push_back({frame, mode, fraction, now});
            GpuLog::Composed entry{frame, mode, fraction, composition, {}};
            for (const FrameGenImage& output : outputs) entry.outputs.push_back(output.swapchain);
            log_->composed.push_back(std::move(entry));
        }
        const float eye_time = mode == FrameGenSynthesisMode::kExtrapolate ? fraction : fraction - 1.0f;
        std::scoped_lock lock(g_xr_mutex);
        for (std::size_t e = 0; e < composition.eyes.size(); ++e) {
            const auto& view = analyzed.views[composition.eyes[e].peripheral];
            g_written[outputs[e].swapchain].push_back(view.x + (view.synthesized ? eye_time * view.shift : 0.0f));
        }
        return true;
    }
    bool SynthesizeComposedStale(std::uint64_t frame, std::uint64_t motion, float fraction,
                                 const FrameGenComposition& composition, const std::vector<FrameGenImage>& outputs,
                                 std::string& error) override {
        if (!log_->stale) {
            error = "the fake backend does not move frames by older motion";
            return false;
        }
        ++log_->compose_calls;
        Analyzed analyzed;
        const TimePoint now = std::chrono::steady_clock::now();
        {
            std::scoped_lock lock(analyzed_mutex_);
            const auto it = std::find_if(analyzed_.begin(), analyzed_.end(), [&](const Analyzed& a) { return a.id == frame; });
            const auto before =
                std::find_if(analyzed_.begin(), analyzed_.end(), [&](const Analyzed& a) { return a.id == motion; });
            bool views_known = it != analyzed_.end() && before != analyzed_.end() && outputs.size() >= composition.eyes.size();
            for (const FrameGenComposeEye& eye : composition.eyes) {
                views_known = views_known && eye.peripheral < it->views.size() && eye.focus < it->views.size();
            }
            if (!views_known || !WritableLocked(*it, false) || !WritableLocked(*before, true)) {
                ++log_->synthesis_failures;
                error = "the real frame or the one before it is no longer kept";
                return false;
            }
            if (now < it->captured_at) {
                ++log_->uncaptured_writes;
            }
            if (motion + 1 != frame || now < before->measured_at) {
                ++log_->stale_wrong_motion;
            }
            analyzed = *it;
        }
        {
            std::scoped_lock lock(log_->syntheses_mutex);
            log_->syntheses.push_back({frame, FrameGenSynthesisMode::kExtrapolate, fraction, now});
            GpuLog::Composed entry{frame, FrameGenSynthesisMode::kExtrapolate, fraction, composition, {}};
            for (const FrameGenImage& output : outputs) entry.outputs.push_back(output.swapchain);
            log_->composed.push_back(std::move(entry));
        }
        ++log_->stale_writes;
        std::scoped_lock lock(g_xr_mutex);
        for (std::size_t e = 0; e < composition.eyes.size(); ++e) {
            g_written[outputs[e].swapchain].push_back(analyzed.views[composition.eyes[e].peripheral].x);
        }
        return true;
    }
    bool WaitIdle() override {
        ++log_->wait_idles;
        return !log_->idle_fails;
    }
    void ResetHistory() override { history_.clear(); }
    void Reset() override {}
    double LastGpuMilliseconds() const override { return 0.75; }
    bool SupportsThreadedPresentation() const override { return log_->threaded; }
    std::optional<FrameGenMemoryBudget> MemoryBudget() const override {
        if (const std::uint64_t game = log_->memory_game) {
            return FrameGenMemoryBudget{game + log_->history_bytes, log_->memory_budget};
        }
        constexpr std::uint64_t gigabyte = 1024ull * 1024 * 1024;
        return FrameGenMemoryBudget{log_->memory_pressure ? 31 * gigabyte + gigabyte / 2 : 16 * gigabyte, 32 * gigabyte};
    }
    std::uint64_t WorkingMemoryBytes() const override {
        ++log_->working_memory_queries;
        return 64ull * 1024 * 1024;
    }
    bool SupportsDepth() const override { return log_->depth; }
    XrSwapchainUsageFlags RequiredDepthUsage() const override {
        return log_->depth ? XR_SWAPCHAIN_USAGE_SAMPLED_BIT : 0;
    }
    bool CaptureDepth(std::size_t, const FrameGenImage&, const FrameGenDepthEncoding&, const FrameGenViewRequest&,
                      std::string& error) override {
        error.clear();
        ++log_->depth_captures;
        return log_->depth;
    }
    bool SupportsEngineMotion() const override { return log_->engine; }
    FrameGenEngineStatus EngineStatus(std::uint64_t after) const override {
        FrameGenEngineStatus status;
        status.validation.frames = log_->verdict_frames;
        status.validation.held = log_->verdicts_held_back;
        status.validation.lead_held = log_->lead_verdicts_held_back;
        if (log_->engine_disabled) status.validation.state = FrameGenEngineValidation::State::kDisabled;
        std::scoped_lock lock(log_->motion_mutex);
        for (const FrameGenEngineCensus& census : log_->census) {
            if (census.sequence > after) status.census.push_back(census);
        }
        return status;
    }
    void SetEnginePrior(const FrameGenEngineConvention& convention) override {
        std::scoped_lock lock(log_->motion_mutex);
        log_->prior = convention;
    }
    bool CaptureMotion(const std::vector<FrameGenMotionJob>& jobs, const std::vector<FrameGenViewRequest>&,
                       std::string& error, std::vector<bool>* resampled) override {
        error.clear();
        std::scoped_lock lock(log_->motion_mutex);
        log_->motion_calls.push_back(jobs);
        log_->motion_captures.push_back(log_->captures);
        if (resampled) {
            resampled->clear();
            for (const FrameGenMotionJob& job : jobs) {
                resampled->push_back(log_->engine && job.capture && !log_->engine_unready);
            }
        }
        return log_->engine;
    }

  private:
    struct Analyzed {
        std::uint64_t id{0};
        TimePoint captured_at{}; // its newest capture has run
        TimePoint measured_at{}; // its motion is measured
        struct View {
            float x{0.0f};
            float shift{0.0f};
            bool synthesized{false};
            // Its ring slots and their generations when analyzed.
            std::uint8_t newest{0};
            std::uint8_t previous{0};
            std::uint32_t newest_generation{0};
            std::uint32_t previous_generation{0};
        };
        std::vector<View> views;
    };
    // A view's history ring: each slot's generation, the slot the next
    // capture writes, and its slots (FrameGenHistoryRing).
    struct Ring {
        std::array<std::uint32_t, kFrameGenHistoryRingMax> generation{};
        std::uint8_t newest{0};
        std::uint8_t size{0};
    };
    // As the real backend's KeptFrame: every view's newest images still in
    // its ring, and unless `exact` its previous ones too (where it was
    // synthesized against them).
    bool WritableLocked(const Analyzed& analyzed, bool exact) const {
        std::scoped_lock lock(ring_mutex_);
        for (std::size_t i = 0; i < analyzed.views.size(); ++i) {
            const auto ring = rings_.find(i);
            if (ring == rings_.end()) return false;
            const Analyzed::View& view = analyzed.views[i];
            if (ring->second.generation[view.newest] != view.newest_generation ||
                (!exact && view.synthesized && ring->second.generation[view.previous] != view.previous_generation)) {
                return false;
            }
        }
        return true;
    }
    struct Mark {
        std::uint64_t id{0};
        TimePoint done{};
    };
    // When every capture up to `mark` has run ({}: long ago).
    TimePoint MarkDone(std::uint64_t mark) const {
        std::scoped_lock lock(marks_mutex_);
        TimePoint done{};
        for (const Mark& entry : marks_) {
            if (entry.id <= mark) done = std::max(done, entry.done);
        }
        return done;
    }
    GpuLog* log_;
    std::vector<FrameGenHistoryState> history_;
    mutable std::mutex analyzed_mutex_;
    std::deque<Analyzed> analyzed_;
    std::uint64_t next_frame_{1};
    std::uint64_t submission_{0};
    TimePoint ofa_free_{};
    std::deque<FrameGenAnalysisTiming> timings_;
    mutable std::mutex marks_mutex_;
    std::deque<Mark> marks_;
    std::uint64_t mark_{0};
    std::map<std::size_t, std::pair<XrSwapchain, std::uint32_t>> captured_; // per view: the image last captured
    struct SetUp {
        FrameGenExtent extent;
        std::uint8_t ring{0};
    };
    std::map<std::size_t, SetUp> set_up_; // GpuLog::setup_views: each view's region and ring
    mutable std::mutex ring_mutex_;
    std::map<std::size_t, Ring> rings_; // per view
    std::set<XrSwapchain> composed_into_; // output images SynthesizeComposed has written (compose_first_delay)
};

// --- fake runtime ------------------------------------------------------------------

struct Submission {
    XrTime time{0};
    std::vector<XrSwapchain> swapchains;
    std::uint32_t layers{0};
    // Per swapchain, how many images it had released: the image shown.
    std::vector<int> releases;
};

struct Runtime {
    std::atomic<XrTime> next_display{1'000'000'000};
    // Paced: each wait blocks until the next refresh, like a compositor.
    std::atomic<bool> paced{false};
    XrDuration period{kPeriod}; // the refresh period (set before the first wait)
    // Paced: refresh N is at epoch + N periods, and is shown at display time
    // display_base + N periods (a wait released at it is for the next). A
    // new refresh period (change_period, taken by the next wait) counts
    // from the last refresh released.
    std::chrono::steady_clock::time_point epoch{std::chrono::steady_clock::now()};
    XrTime display_base{1'000'000'000};
    std::atomic<XrDuration> change_period{0};
    std::int64_t last_tick{0};
    // The next wait alone reports this period (0: none).
    std::atomic<XrDuration> next_period{0};
    // Paced waits released within max(1 ms, a tenth of a refresh) of being
    // asked for, and waits the echo (below) returned with a multiple.
    std::atomic<int> quick_releases{0};
    std::atomic<int> echoed_multiples{0};
    std::atomic<int> outstanding_waits{0};
    std::atomic<bool> ordering_violation{false};
    std::atomic<bool> fail_next_submit{false};
    std::atomic<bool> fail_next_wait{false};
    // False: the headset is off (waits report shouldRender false).
    std::atomic<bool> should_render{true};
    // Frames begun and never ended, discarded by the next begin
    // (XR_FRAME_DISCARDED): the runtime showed its last frame again.
    std::atomic<int> discarded{0};
    std::atomic<bool> used_destroyed{false};
    std::vector<XrSwapchain> destroyed; // under g_xr_mutex
    std::vector<XrSpace> destroyed_spaces; // under g_xr_mutex
    std::atomic<bool> used_destroyed_space{false};
    // Submissions showing an output image generated for another eye position
    // than the views submitted with it (another frame's, or none).
    std::atomic<int> mismatched_images{0};
    // Projections submitted with other than two views (a stereo runtime's).
    std::atomic<int> not_stereo{0};
    std::atomic<int> wait_sleep_ms{0};
    // Runtime motion smoothing (SteamVR Motion Smoothing, Meta ASW, Virtual
    // Desktop SSW, Pimax Smart Smoothing) holds the app to half the refresh
    // rate (or a third, with throttle_refreshes 3) through its waits and
    // fills the other refreshes itself. How a runtime reports that is not
    // documented, so each way is modeled (paced runtimes only): kWaits
    // releases waits throttle_refreshes refreshes apart and reports the
    // refresh period unchanged; kPeriod also reports throttle_refreshes times
    // the period. `throttled` turns it on and off; with throttle_on_after set
    // the runtime decides itself, as one judging the frames it gets: on after
    // that many late frames (a frame ended after its display time, or less
    // than deadline_lead before it), off after throttle_off_after frames in
    // a row on time. A wait asked for after the refresh it would be held to
    // is released at the next one, unless throttle_late_at_once: then at
    // once, for the refresh just past (on the refresh grid).
    enum class Throttle { kWaits, kPeriod };
    Throttle throttle{Throttle::kWaits};
    int throttle_refreshes{2}; // set before the first wait
    std::atomic<bool> throttled{false};
    int throttle_on_after{0};  // 0: only `throttled` decides (set before the first wait)
    int throttle_off_after{0};
    XrDuration deadline_lead{0};
    bool throttle_late_at_once{false}; // set before the first wait
    // SteamVR with Pimax's headset driver, as SteamVR 2.17.10 was seen to
    // behave in a flight (paced runtimes only, a throttle going first): a
    // wait asked for before the refresh after the last one's release blocks
    // until that refresh, as a paced runtime's does. One asked for later
    // returns at once, for a display time as far after the last as its
    // caller took (off the refresh grid), and reports its caller's own
    // interval since the last release, rounded to whole refreshes, as the
    // period: at most kEchoMostRefreshes, and one again after a gap over
    // kEchoResetAfter. It holds nothing back; the period only echoes the
    // caller's own pace. The cap and the reset are approximate: in the
    // flight, intervals of 46-49 ms were reported as five refreshes (where
    // rounding gives four), and gaps from about 50 ms mostly came back as
    // one. Tests pin how such periods are handled, not where the runtime's
    // limits lie.
    static constexpr std::int64_t kEchoMostRefreshes = 5;
    static constexpr std::chrono::milliseconds kEchoResetAfter{60};
    std::atomic<bool> echo{false};
    std::chrono::steady_clock::time_point last_release{};
    // Varjo's runtime (4.14.2, an Aero, in DCS), as seen in a flight (paced
    // runtimes only): a wait asked for more than clock_jump_after after the
    // last one's release (the game loading a mission) returns a display time
    // far past its refresh's, clock_jump_factor times that gap ahead. From
    // then on display times never go back: each wait still blocks until its
    // refresh, but reports its display time only kClockCreep past the last
    // until the refreshes' own times pass it again (in the flight, +52 s
    // after a 26 s gap, then a minute of 10 µs steps). jump_next does the
    // same once, at the next wait, by that much, without a gap.
    static constexpr XrDuration kClockCreep = 10'000;
    std::chrono::milliseconds clock_jump_after{0}; // 0: off (set before the first wait)
    double clock_jump_factor{2.0};
    std::atomic<XrDuration> jump_next{0};
    // SteamVR (2.17.10, Pimax's headset driver) after a wait asked for more
    // than lag_after_gap after the last one's release: it reports a display
    // time only a refresh after the last, as if no time had passed, and the
    // next wait its refresh's own again: display times lag, then catch up
    // (in flights, by up to two seconds). Nothing ran ahead.
    std::chrono::milliseconds lag_after_gap{0}; // 0: off (set before the first wait)
    std::atomic<int> lagged_waits{0};
    // The next wait alone reports a display time this much earlier than its
    // refresh's (a session's first wait seen late, or a runtime lagging once).
    std::atomic<XrDuration> lag_next{0};
    // While set, display times stop moving (each wait still blocks a
    // refresh): SteamVR returning the same display time during a game's load.
    // Cleared, they are their refreshes' own again at once.
    std::atomic<bool> stall_clock{false};
    XrTime clock_floor{0};          // under g_xr_mutex: the last display time reported
    std::atomic<int> crept_waits{0}; // waits reported at the floor instead of their refresh's time
    // Each submission takes this long (a runtime slow to take frames, or a
    // caller held up after each): its caller asks for its next wait late.
    std::atomic<int> submit_sleep_us{0};
    // The next submission alone takes this much longer (its caller's hitch).
    std::atomic<int> stall_next_submit_us{0};
    // The next wait that blocks (paced runtimes only) alone returns this long
    // after its refresh: its caller's thread woken late, as a system-wide
    // hitch holds it. The runtime released it on time (last_release).
    std::atomic<int> oversleep_next_release_us{0};
    // The next xrBeginFrame alone takes this long: the frame it begins goes
    // to xrEndFrame late. Under g_xr_mutex: that frame's index in
    // submitted_at (-1: none yet).
    std::atomic<int> stall_next_begin_us{0};
    std::int64_t stalled_submission{-1};
    // A wait first waits for the frame begun before it to end, as a runtime
    // may (paced runtimes only): a game that waits for its next frame while
    // it renders this one, as MSFS does, is then released at the first
    // refresh after that frame ends.
    std::atomic<bool> wait_for_end{false};
    std::condition_variable ended_cv; // with g_xr_mutex: a frame ended
    // Under g_xr_mutex: late frames this session, on/off switches, and the
    // automatic throttle's counts.
    int late_frames{0};
    int throttle_switches{0};
    int late_count{0};
    int on_time_in_row{0};
    // Every Nth wait misses a refresh: it is released a refresh later than
    // asked for (paced runtimes only; 0: none).
    std::atomic<int> miss_every{0};
    // Throttle::kPeriod reports the throttled period one wait late, as
    // PimaxXR does with Pimax's Smart Smoothing (its frame duration is
    // updated in xrBeginFrame, the next xrWaitFrame reports it; pimax-openxr
    // frame.cpp): the first held wait still reports the refresh period, the
    // first wait after the hold ends still twice it.
    bool period_one_late{false}; // set before the first wait
    bool period_throttled{false}; // under g_xr_mutex: what the next wait reports
    // The next waits (paced runtimes only) report a display time 1 ns after
    // the last, still blocking a refresh each: PimaxXR clamps a prediction of
    // PVR's that did not advance (pimax-openxr frame.cpp xrWaitFrame).
    std::atomic<int> clamp_next{0};
    std::atomic<int> clamped_waits{0};
    // ...and reports twice the period for that wait, as SteamVR with Pimax's
    // driver does after its compositor misses a refresh.
    std::atomic<bool> miss_reports_multiple{false};
    std::int64_t paced_waits{0};
    // A runtime holding a call (as one may while its session stops, until
    // the session ends): the next waits (hold_waits) or submissions
    // (hold_submits) block until ReleaseHolds; a held wait then fails, as a
    // runtime's whose session ended.
    std::mutex hold_mutex;
    std::condition_variable hold_cv;
    bool hold_waits{false};
    bool hold_submits{false};
    std::atomic<int> held{0}; // calls inside a hold now
    bool begun{false};

    void HoldWaits() {
        std::scoped_lock lock(hold_mutex);
        hold_waits = true;
    }
    void HoldSubmits() {
        std::scoped_lock lock(hold_mutex);
        hold_submits = true;
    }
    void ReleaseHolds() {
        {
            std::scoped_lock lock(hold_mutex);
            hold_waits = hold_submits = false;
        }
        hold_cv.notify_all();
    }
    // Whether a call was held (it returned once released).
    bool HoldIf(bool Runtime::*flag) {
        std::unique_lock lock(hold_mutex);
        if (!(this->*flag)) return false;
        ++held;
        hold_cv.wait(lock, [&] { return !(this->*flag); });
        --held;
        return true;
    }
    // Until a call is inside a hold, at most `limit`.
    bool WaitHeld(std::chrono::milliseconds limit) {
        const auto until = std::chrono::steady_clock::now() + limit;
        while (held.load() == 0) {
            if (std::chrono::steady_clock::now() > until) return false;
            std::this_thread::sleep_for(1ms);
        }
        return true;
    }
    // The automatic throttle (under g_xr_mutex): late frames turn it on,
    // unless a run of frames on time came between them.
    void JudgeFrame(bool late) {
        late_frames += late ? 1 : 0;
        on_time_in_row = late ? 0 : on_time_in_row + 1;
        if (throttle_on_after <= 0) return;
        if (!throttled) {
            late_count = on_time_in_row >= throttle_off_after ? 0 : late_count + (late ? 1 : 0);
            if (late_count >= throttle_on_after) {
                throttled = true;
                ++throttle_switches;
                late_count = on_time_in_row = 0;
            }
        } else if (on_time_in_row >= throttle_off_after) {
            throttled = false;
            ++throttle_switches;
            on_time_in_row = 0;
        }
    }
    int LateFrames() {
        std::scoped_lock lock(g_xr_mutex);
        return late_frames;
    }
    int ThrottleSwitches() {
        std::scoped_lock lock(g_xr_mutex);
        return throttle_switches;
    }
    std::vector<XrTime> submitted_times;
    std::vector<std::chrono::steady_clock::time_point> submitted_at;
    std::vector<std::vector<XrSwapchain>> submitted_swapchains;
    // Each submission's first layer's projection views as submitted (their
    // `next` pointers are not followed).
    std::vector<std::vector<XrCompositionLayerProjectionView>> submitted_views;
    std::vector<bool> submitted_depth;
    std::vector<float> submitted_left_x; // the first projection view's position

    FrameGenRuntimeCalls Calls() {
        FrameGenRuntimeCalls calls;
        calls.wait = [this](XrSession, const XrFrameWaitInfo*, XrFrameState* state) {
            if (fail_next_wait.exchange(false)) return XR_ERROR_RUNTIME_FAILURE;
            if (HoldIf(&Runtime::hold_waits)) return XR_ERROR_SESSION_NOT_RUNNING;
            if (++outstanding_waits > 1) ordering_violation = true;
            if (wait_sleep_ms) std::this_thread::sleep_for(std::chrono::milliseconds(wait_sleep_ms));
            const auto report = [&](XrTime display_time, XrDuration reported) {
                state->predictedDisplayTime = display_time;
                const XrDuration once = next_period.exchange(0);
                state->predictedDisplayPeriod = once ? once : reported;
                state->shouldRender = should_render ? XR_TRUE : XR_FALSE;
                return XR_SUCCESS;
            };
            if (paced) {
                if (wait_for_end) {
                    std::unique_lock lock(g_xr_mutex);
                    ended_cv.wait_for(lock, 1s, [&] { return !begun; });
                }
                if (const XrDuration changed = change_period.exchange(0)) {
                    std::scoped_lock lock(g_xr_mutex);
                    epoch += std::chrono::nanoseconds(last_tick * period);
                    display_base += last_tick * period;
                    last_tick = 0;
                    period = changed;
                }
                const auto refresh = std::chrono::nanoseconds(period);
                const auto quick = std::max<std::chrono::nanoseconds>(1ms, refresh / 10);
                const bool throttling = throttled.load();
                const auto asked = std::chrono::steady_clock::now();
                if (echo && !throttling && last_release != std::chrono::steady_clock::time_point{} &&
                    (asked - epoch) / refresh > last_tick) {
                    const auto interval = asked - last_release;
                    std::int64_t refreshes = (interval + refresh / 2) / refresh;
                    if (refreshes < 1 || interval > kEchoResetAfter) refreshes = 1;
                    refreshes = std::min(refreshes, kEchoMostRefreshes);
                    last_tick = (asked - epoch) / refresh;
                    last_release = asked;
                    ++quick_releases;
                    echoed_multiples += refreshes >= 2 ? 1 : 0;
                    return report(display_base + std::chrono::duration_cast<std::chrono::nanoseconds>(asked - epoch).count() +
                                      period,
                                  refreshes * period);
                }
                const auto previous_release = last_release;
                const bool miss = miss_every > 0 && ++paced_waits % miss_every == 0;
                const std::int64_t held_to = last_tick + (throttling ? throttle_refreshes : 1);
                std::int64_t tick = (asked - epoch) / refresh + (miss ? 2 : 1);
                if (throttling && throttle_late_at_once && (asked - epoch) / refresh >= held_to) {
                    tick = (asked - epoch) / refresh;
                } else {
                    tick = std::max(tick, held_to);
                }
                last_tick = tick;
                last_release = epoch + tick * refresh;
                quick_releases += last_release - asked < quick ? 1 : 0;
                SleepPrecise(epoch + tick * refresh);
                if (const int over = oversleep_next_release_us.exchange(0)) {
                    SleepPrecise(epoch + tick * refresh + std::chrono::microseconds(over));
                }
                XrTime display = display_base + (tick + 1) * period;
                const XrDuration jump = jump_next.exchange(0);
                {
                    std::scoped_lock lock(g_xr_mutex);
                    const auto gap = asked - previous_release;
                    if (clock_jump_after > 0ms && previous_release != std::chrono::steady_clock::time_point{} &&
                        gap > clock_jump_after) {
                        const auto ahead = static_cast<XrDuration>(
                            clock_jump_factor * static_cast<double>(std::chrono::nanoseconds(gap).count()));
                        clock_floor = std::max(clock_floor, display + ahead);
                    }
                    if (jump > 0) clock_floor = std::max(clock_floor, display + jump);
                    if (lag_after_gap > 0ms && clock_floor > 0 && previous_release != std::chrono::steady_clock::time_point{} &&
                        gap > lag_after_gap && clock_floor + period < display) {
                        display = clock_floor + period;
                        ++lagged_waits;
                    }
                    if (const XrDuration lag = lag_next.exchange(0)) {
                        display = std::max(clock_floor + kClockCreep, display - lag);
                    }
                    if (clamp_next > 0 && clock_floor > 0) {
                        --clamp_next;
                        ++clamped_waits;
                        display = clock_floor + 1;
                    }
                    if (display <= clock_floor || (stall_clock && clock_floor > 0)) {
                        display = clock_floor + kClockCreep;
                        ++crept_waits;
                    }
                    clock_floor = display;
                }
                bool reported_throttled = throttling;
                if (period_one_late) {
                    std::scoped_lock lock(g_xr_mutex);
                    reported_throttled = std::exchange(period_throttled, throttling);
                }
                return report(display, reported_throttled && throttle == Throttle::kPeriod ? throttle_refreshes * period
                                       : miss && miss_reports_multiple                  ? 2 * period
                                                                                        : period);
            }
            return report(next_display.fetch_add(period), period);
        };
        calls.begin = [this](XrSession, const XrFrameBeginInfo*) {
            if (outstanding_waits.load() != 1) ordering_violation = true;
            --outstanding_waits;
            if (const int stall = stall_next_begin_us.exchange(0)) {
                {
                    std::scoped_lock lock(g_xr_mutex);
                    stalled_submission = static_cast<std::int64_t>(submitted_at.size());
                }
                SleepPrecise(std::chrono::steady_clock::now() + std::chrono::microseconds(stall));
            }
            std::scoped_lock lock(g_xr_mutex);
            const bool open = begun;
            begun = true;
            if (open) {
                // A frame begun and never ended: discarded, as OpenXR does
                // (the runtime keeps showing its last frame).
                ++discarded;
                return XR_FRAME_DISCARDED;
            }
            return XR_SUCCESS;
        };
        calls.submit = [this](XrSession, const XrFrameEndInfo* info) {
            HoldIf(&Runtime::hold_submits);
            if (const int sleep = submit_sleep_us + stall_next_submit_us.exchange(0)) {
                SleepPrecise(std::chrono::steady_clock::now() + std::chrono::microseconds(sleep));
            }
            std::scoped_lock lock(g_xr_mutex);
            if (!begun) ordering_violation = true;
            begun = false;
            ended_cv.notify_all();
            if (fail_next_submit.exchange(false)) return XR_ERROR_TIME_INVALID;
            if (paced) {
                // Display time t is shown at epoch + (t - display_base) (the
                // wait for it was released a refresh before).
                const auto shown = epoch + std::chrono::nanoseconds(info->displayTime - display_base);
                JudgeFrame(std::chrono::steady_clock::now() + std::chrono::nanoseconds(deadline_lead) > shown);
            }
            submitted_times.push_back(info->displayTime);
            submitted_at.push_back(std::chrono::steady_clock::now());
            for (std::uint32_t layer = 0; layer < info->layerCount; ++layer) {
                std::vector<XrSwapchain> used;
                XrSpace space = XR_NULL_HANDLE;
                if (info->layers[layer]->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION) {
                    const auto* p = reinterpret_cast<const XrCompositionLayerProjection*>(info->layers[layer]);
                    for (std::uint32_t v = 0; v < p->viewCount; ++v) used.push_back(p->views[v].subImage.swapchain);
                    space = p->space;
                    not_stereo += p->viewCount != 2 ? 1 : 0;
                } else if (info->layers[layer]->type == XR_TYPE_COMPOSITION_LAYER_QUAD) {
                    const auto* q = reinterpret_cast<const XrCompositionLayerQuad*>(info->layers[layer]);
                    used.push_back(q->subImage.swapchain);
                    space = q->space;
                }
                if (std::find(destroyed_spaces.begin(), destroyed_spaces.end(), space) != destroyed_spaces.end()) {
                    used_destroyed_space = true;
                }
                for (const XrSwapchain swapchain : used) {
                    if (std::find(destroyed.begin(), destroyed.end(), swapchain) != destroyed.end() ||
                        std::find(g_destroyed.begin(), g_destroyed.end(), swapchain) != g_destroyed.end()) {
                        used_destroyed = true;
                    }
                }
            }
            std::vector<XrSwapchain> swapchains;
            std::vector<int> releases;
            bool depth = false;
            float left_x = 0.0f;
            if (info->layerCount) {
                const auto* projection = reinterpret_cast<const XrCompositionLayerProjection*>(info->layers[0]);
                for (std::uint32_t i = 0; i < projection->viewCount; ++i) {
                    swapchains.push_back(projection->views[i].subImage.swapchain);
                    releases.push_back(g_releases[projection->views[i].subImage.swapchain]);
                    depth = depth || projection->views[i].next != nullptr;
                    const auto shown = g_shown.find(projection->views[i].subImage.swapchain);
                    if (shown != g_shown.end() && !(std::abs(shown->second - projection->views[i].pose.position.x) < 1e-5f)) {
                        ++mismatched_images;
                    }
                }
                left_x = projection->viewCount ? projection->views[0].pose.position.x : 0.0f;
            }
            submitted_swapchains.push_back(swapchains);
            if (info->layerCount) {
                const auto* projection = reinterpret_cast<const XrCompositionLayerProjection*>(info->layers[0]);
                submitted_views.emplace_back(projection->views, projection->views + projection->viewCount);
            } else {
                submitted_views.emplace_back();
            }
            submitted_depth.push_back(depth);
            submitted_left_x.push_back(left_x);
            log.push_back({info->displayTime, swapchains, info->layerCount, releases});
            return XR_SUCCESS;
        };
        return calls;
    }

    std::size_t Submissions() {
        std::scoped_lock lock(g_xr_mutex);
        return submitted_times.size();
    }

    std::vector<Submission> Snapshot() {
        std::scoped_lock lock(g_xr_mutex);
        return log;
    }

    std::vector<Submission> log;
};

// All observations use the dispatch mutex, including the runtime's log.
struct RefusedOutputRelease {
    Runtime& runtime;
    XrSwapchain eye;
    int remaining;
    int attempts{0};
    std::uint32_t cursor{0};
    int prior_releases{0};
    std::size_t first{0};
    std::size_t past{0};
    bool recovered{false};

    XrResult operator()(XrSwapchain swapchain) {
        if (swapchain != eye || recovered) return XR_SUCCESS;
        const auto& images = g_images.at(eye);
        if (attempts++ == 0) {
            first = runtime.log.size();
            cursor = images.cursor;
            prior_releases = g_releases[eye];
        }
        Check(images.cursor == cursor && images.acquired.size() == 1 && images.waited == 1 &&
                  g_written[eye].size() == 1,
              "refused release: retry the same written image without acquiring, waiting or writing again");
        if (remaining > 0) {
            --remaining;
            return XR_ERROR_RUNTIME_FAILURE;
        }
        recovered = true;
        past = runtime.log.size();
        return XR_SUCCESS;
    }

    void CheckSubmissions() const {
        Check(recovered && attempts >= 2, "refused release: the runtime accepted the retry");
        for (std::size_t i = first; i < past; ++i) {
            const auto& used = runtime.log[i].swapchains;
            Check(std::find(used.begin(), used.end(), eye) == used.end(),
                  "refused release: no submission names the incomplete pair, even to repeat its old views");
        }
        bool fresh = false;
        for (std::size_t i = past; i < runtime.log.size(); ++i) {
            const auto& submission = runtime.log[i];
            fresh = fresh || (submission.swapchains.size() == 2 && submission.swapchains[1] == eye &&
                               submission.releases[1] > prior_releases + 1);
        }
        Check(fresh, "refused release: a fresh stereo write is presented after the retry on the same outputs");
    }
};

// --- application ------------------------------------------------------------------

const XrSwapchain kLeft = reinterpret_cast<XrSwapchain>(0x11);
const XrSwapchain kRight = reinterpret_cast<XrSwapchain>(0x12);
const XrSession kSession = reinterpret_cast<XrSession>(0x1);
const XrSpace kSpace = reinterpret_cast<XrSpace>(0x2);

struct App {
    FrameGenPresenter& presenter;
    Runtime& runtime;
    FrameGenRuntimeCalls calls;
    std::uint32_t image{0};
    XrCompositionLayerDepthInfoKHR depth{XR_TYPE_COMPOSITION_LAYER_DEPTH_INFO_KHR};
    std::array<XrCompositionLayerProjectionView, 2> views{};
    XrCompositionLayerProjection projection{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    XrCompositionLayerQuad quad{XR_TYPE_COMPOSITION_LAYER_QUAD};
    XrCompositionLayerBaseHeader unknown{static_cast<XrStructureType>(1000999999)};
    std::vector<const XrCompositionLayerBaseHeader*> layers{
        reinterpret_cast<const XrCompositionLayerBaseHeader*>(&projection)};
    // MSFS ends each frame one period after the display time it was given.
    int end_offset_periods{0};
    const void* end_next{nullptr};
    // The eyes move sideways at this many m/s: each frame is rendered from
    // where they are at the display time it was given.
    double eye_speed{0.0};
    std::mutex periods_mutex;
    std::map<XrTime, XrDuration> periods;
    // Run before each begin and each release: the game's own GPU work
    // (GpuLog::GameFrame) and what a test records around it.
    std::function<void()> before_begin;
    std::function<void()> before_release;
    // Run in each end before the presenter's: what the layer does there
    // first (its engine motion record and census), with the frame's time.
    std::function<void(XrTime)> before_end;

    App(FrameGenPresenter& p, Runtime& r) : presenter(p), runtime(r), calls(r.Calls()) {
        for (int eye = 0; eye < 2; ++eye) {
            auto& view = views[eye];
            view = {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW};
            view.next = &depth;
            view.pose.orientation.w = 1.0f;
            view.fov = {-0.8f, 0.8f, 0.8f, -0.8f};
            view.subImage.swapchain = eye ? kRight : kLeft;
            view.subImage.imageRect = {{0, 0}, {1600, 1600}};
        }
        projection.space = kSpace;
        projection.viewCount = 2;
        projection.views = views.data();
        quad.space = kSpace;
        quad.subImage.swapchain = reinterpret_cast<XrSwapchain>(0x13);
        quad.size = {1.0f, 0.5f};
        quad.pose.orientation.w = 1.0f;
    }

    XrFrameState Wait() {
        XrFrameWaitInfo info{XR_TYPE_FRAME_WAIT_INFO};
        XrFrameState state{XR_TYPE_FRAME_STATE};
        Check(XR_SUCCEEDED(presenter.WaitFrame(kSession, &info, &state, calls)), "app wait");
        std::scoped_lock lock(periods_mutex);
        periods[state.predictedDisplayTime] = state.predictedDisplayPeriod;
        if (periods.size() > 64) periods.erase(periods.begin());
        return state;
    }

    void Begin() {
        if (before_begin) before_begin();
        XrFrameBeginInfo info{XR_TYPE_FRAME_BEGIN_INFO};
        Check(XR_SUCCEEDED(presenter.BeginFrame(kSession, &info, calls)), "app begin");
    }

    // The layer's release hook: note the index, capture, then forward.
    void Release() {
        if (before_release) before_release();
        image = (image + 1) % 3;
        for (const XrSwapchain swapchain : {kLeft, kRight, depth.subImage.swapchain}) {
            if (!swapchain) continue;
            presenter.NoteRelease(swapchain, image);
            presenter.CaptureOnRelease(swapchain, image);
        }
    }

    XrResult End(XrTime display_time, bool layers = true) {
        XrFrameEndInfo info{XR_TYPE_FRAME_END_INFO};
        info.next = end_next;
        info.displayTime = display_time;
        for (auto& view : views) {
            view.pose.position.x = static_cast<float>(eye_speed * static_cast<double>(display_time - 1'000'000'000) * 1e-9);
        }
        if (end_offset_periods) {
            std::scoped_lock lock(periods_mutex);
            const auto it = periods.find(display_time);
            if (it != periods.end()) info.displayTime += it->second * end_offset_periods;
        }
        info.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
        info.layerCount = layers ? static_cast<std::uint32_t>(this->layers.size()) : 0;
        info.layers = layers ? this->layers.data() : nullptr;
        if (before_end) before_end(info.displayTime);
        return presenter.EndFrame(kSession, &info, calls);
    }

    XrFrameState Frame(bool layers = true) {
        const XrFrameState state = Wait();
        Begin();
        Release();
        Check(XR_SUCCEEDED(End(state.predictedDisplayTime, layers)), "app end");
        return state;
    }
};

FrameGenSwapchainDispatch Dispatch() {
    return {Formats, Create, Destroy, Images, Acquire, WaitImage, Release, LocateViews};
}

constexpr XrSwapchainUsageFlags kAppUsage =
    XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_SRC_BIT;

// Dynamic engages after a short run below the refresh rate; the benefit
// guard and probes keep their own times unless a test shortens them.
FrameGenDynamicPolicy QuickDynamic() {
    FrameGenDynamicPolicy policy;
    policy.engage_after = 300ms;
    policy.settle = 250ms;
    return policy;
}

// As QuickDynamic, for a game that must stay standing by: a hitch lowers
// its rate (measured over a second) for that second, and standing by
// engages only after longer than that below the refresh rate (as with the
// default policy).
FrameGenDynamicPolicy SteadyDynamic() {
    FrameGenDynamicPolicy policy = QuickDynamic();
    policy.engage_after = 1200ms;
    return policy;
}

// Dynamic with every decision quick: the guard judges 300 ms windows, a
// stand-down holds 600 ms; probes stay off.
FrameGenDynamicPolicy GuardDynamic() {
    FrameGenDynamicPolicy policy = QuickDynamic();
    policy.settle = 200ms;
    policy.guard_window = 300ms;
    policy.hold = 600ms;
    policy.hold_max = 2400ms;
    policy.probe_after = 600s;
    policy.probe_max = 600s;
    return policy;
}

// Every rule off: Auto as it judged before them.
FrameGenAutoRules AutoRulesOff() {
    FrameGenAutoRules rules;
    rules.cadence_filter = false;
    rules.engage_below = false;
    rules.reach = false;
    rules.cause_backoff = false;
    return rules;
}

// The rules a presenter starts with here. Off: the tests written before the
// rules assert what Auto did then, and with every rule off it must still do
// exactly that. The rules' own tests set them (AutoGame), and the probe
// tests run a second time with them on (main).
FrameGenAutoRules g_auto_rules = AutoRulesOff();
// ...and the Dynamic policy, where not QuickDynamic: with the rules on Auto
// takes its rate thresholds and times from it.
std::optional<FrameGenDynamicPolicy> g_start_dynamic_policy;

void StartPresenter(FrameGenPresenter& presenter, GpuLog& gpu, FrameGenSynthesisMode mode,
                    std::int64_t format = kFormat, XrSwapchainUsageFlags usage = kAppUsage,
                    FrameGenMultiplier multiplier = FrameGenMultiplier::k2, Logger* logger = nullptr) {
    FrameGenResolvedSettings settings;
    settings.enabled = true;
    settings.synthesis_mode = mode;
    settings.multiplier = multiplier;
    presenter.Configure(settings);
    presenter.SetEngagementPolicy(3, 0ms);
    presenter.SetDynamicPolicy(g_start_dynamic_policy ? *g_start_dynamic_policy : QuickDynamic());
    presenter.Start(kSession, nullptr, Dispatch(), logger, nullptr,
                    [&](const void*, std::string&) { return std::make_unique<FakeGpu>(&gpu); });
    presenter.SetAutoRules(g_auto_rules);
    presenter.TrackSwapchain(kLeft, format, 1, usage);
    presenter.TrackSwapchain(kRight, format, 1, usage);
    std::scoped_lock lock(g_xr_mutex);
    g_creates = 0;
    g_create_sizes.clear();
    g_destroyed.clear();
    g_wait_timeouts = 0;
    g_wait_timeouts_on_create = 0;
    g_wait_image_delay = std::chrono::microseconds(0);
    g_release_violation = false;
}

void TestInterpolationPacing() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    StartPresenter(presenter, gpu, FrameGenSynthesisMode::kInterpolate);
    Check(presenter.OwnsPacing(), "presenter with a backend owns pacing");
    XrSwapchainCreateInfo color{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    color.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
    XrSwapchainCreateInfo depth = color;
    depth.usageFlags = XR_SWAPCHAIN_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    Check(presenter.SourceUsage(color) == XR_SWAPCHAIN_USAGE_TRANSFER_SRC_BIT && presenter.SourceUsage(depth) == 0,
          "only color swapchains get capture usage");

    App app(presenter, runtime);
    for (int i = 0; i < 3; ++i) {
        Check(app.Frame().predictedDisplayPeriod == kPeriod, "pass-through keeps the runtime period");
    }
    Check(runtime.Submissions() == 3 && gpu.executes == 0, "no generation before engagement");
    Check(presenter.Status().state == FrameGenState::kWaiting, "waiting before engagement");
    Check(gpu.captures == 0, "frames passed straight through are not captured (" + std::to_string(gpu.captures.load()) + ")");

    // Engaged: each app frame owns two runtime frames.
    const XrTime slot = runtime.next_display.load();
    const XrFrameState first = app.Frame();
    Check(gpu.captures == 2 && gpu.last_capture.image_index == app.image && gpu.last_capture.rect.extent.width == 1600,
          "the first engaged frame's released images are captured with the last frame's view regions");
    Check(first.predictedDisplayPeriod == 2 * kPeriod, "engaged app sees a doubled period");
    Check(first.predictedDisplayTime == slot + kPeriod, "engaged app renders for the following slot");
    Check(runtime.Submissions() == 5, "engaged frame submits two runtime frames");
    Check(runtime.submitted_times[3] == slot && runtime.submitted_times[4] == slot + kPeriod,
          "generated frame takes slot k, the real frame slot k + 1");
    Check(gpu.executes == 1 && !gpu.last[0].request.synthesize, "first engaged frame primes history with a still");
    Check(runtime.submitted_swapchains[3][0] != kLeft && runtime.submitted_swapchains[3][1] != kRight,
          "slot k presents the layer-owned output images");
    Check(runtime.submitted_depth[3] && runtime.submitted_depth[4],
          "the newest frame and an unchanged copy of it (the priming still) carry its depth");
    Check(runtime.submitted_swapchains[4][0] == kLeft && runtime.submitted_swapchains[4][1] == kRight,
          "slot k + 1 presents the application's own images");
    Check(gpu.last[0].source.image_index == app.image, "generation reads the image the app released");

    app.Frame();
    Check(gpu.executes == 2 && gpu.last[0].request.synthesize && gpu.last[1].request.synthesize,
          "continuous frames synthesize");
    Check(gpu.tuning.generated == 1 && std::abs(gpu.tuning.fractions[0] - 0.5f) < 1e-4f,
          "interpolation sits halfway between real frames");
    Check(presenter.Status().state == FrameGenState::kActive && presenter.Status().generated == 1, "active and generating");

    // A frame without layers keeps its slot and skips the extra runtime frame.
    const std::size_t before = runtime.Submissions();
    app.Frame(false);
    Check(runtime.Submissions() == before + 1, "empty engaged frame submits once");
    Check(app.Frame().predictedDisplayPeriod == kPeriod, "an empty frame drops back to pass-through");
    Check(!runtime.ordering_violation && !g_release_violation, "runtime and image calls stayed ordered");
    presenter.Stop();
    Check(!presenter.Started(), "stop releases the session");
}

// The backend's working memory (a driver query per image it holds) feeds
// only the log: asked for at most once a second, not on every real frame.
void TestWorkingMemoryAskedOncePerSecond() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    StartPresenter(presenter, gpu, FrameGenSynthesisMode::kInterpolate);
    App app(presenter, runtime);
    const auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < 40; ++i) {
        app.Frame();
    }
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    const int executes = gpu.executes.load();
    const int queries = gpu.working_memory_queries.load();
    Check(executes >= 30, "working memory: frames were generated (" + std::to_string(executes) + ")");
    Check(queries >= 1 && queries <= 1 + static_cast<int>(seconds),
          "working memory: asked " + std::to_string(queries) + " times for " + std::to_string(executes) +
              " executes in " + std::to_string(seconds) + " s");
    presenter.Stop();
}

void TestExtrapolationPacing() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    StartPresenter(presenter, gpu, FrameGenSynthesisMode::kExtrapolate);
    App app(presenter, runtime);
    for (int i = 0; i < 3; ++i) app.Frame();
    app.Frame();
    Check(runtime.submitted_swapchains[3][0] == kLeft, "the first extrapolated slot repeats the real frame");
    Check(gpu.executes == 1, "extrapolation generates after the first submission");
    app.Frame();
    Check(runtime.submitted_swapchains[5][0] != kLeft, "next slot k shows the extrapolated frame");
    Check(gpu.tuning.generated == 1 && std::abs(gpu.tuning.fractions[0] - 0.5f) < 1e-4f,
          "extrapolation pushes half an app frame forward");
    // A recreated reference space must not reach the runtime through a stale
    // extrapolated layer.
    app.projection.space = reinterpret_cast<XrSpace>(0x3);
    app.Frame();
    Check(runtime.submitted_swapchains[7][0] == kLeft, "a space change repeats the real frame instead of a stale layer");
    Check(!runtime.ordering_violation && !g_release_violation, "extrapolation kept calls ordered");
}

bool IsAppImage(const std::vector<XrSwapchain>& swapchains) {
    return swapchains.size() == 2 && swapchains[0] == kLeft && swapchains[1] == kRight;
}

// Both ways the batch backend releases its outputs: inline after writing
// them, and on the game's slot when the presenter thread interpolates.
void TestBatchOutputReleaseRefusal() {
    for (bool threaded : {false, true}) {
        FrameGenPresenter presenter;
        GpuLog gpu;
        Runtime runtime;
        gpu.threaded = runtime.paced = threaded;
        StartPresenter(presenter, gpu, FrameGenSynthesisMode::kInterpolate);
        App app(presenter, runtime);
        app.eye_speed = 0.5;
        for (int i = 0; i < 12; ++i) app.Frame();
        const auto warm = runtime.Snapshot();
        const auto generated = std::find_if(warm.rbegin(), warm.rend(), [](const Submission& entry) {
            return entry.swapchains.size() == 2 && !IsAppImage(entry.swapchains);
        });
        Check(generated != warm.rend(), "batch release: generated outputs were presented first");
        RefusedOutputRelease fault{runtime, generated->swapchains[1], 1};
        {
            std::scoped_lock lock(g_xr_mutex);
            g_output_release = std::ref(fault);
        }
        for (int i = 0; i < 12; ++i) app.Frame();
        {
            std::scoped_lock lock(g_xr_mutex);
            g_output_release = {};
            fault.CheckSubmissions();
            Check(fault.past > fault.first && IsAppImage(runtime.log[fault.first].swapchains),
                  "batch release: the rejected batch yields its slot to the game frame");
        }
        presenter.Stop();
        Check(!runtime.ordering_violation && !g_release_violation && runtime.mismatched_images == 0,
              "batch release: ordered calls and every eye image matches its submitted pose");
    }
}

void TestTripleInterpolation() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    StartPresenter(presenter, gpu, FrameGenSynthesisMode::kInterpolate, kFormat, kAppUsage, FrameGenMultiplier::k3);
    App app(presenter, runtime);
    for (int i = 0; i < 3; ++i) app.Frame();

    // Engaged at 3x: each app frame owns three runtime frames.
    const XrTime slot = runtime.next_display.load();
    const XrFrameState first = app.Frame();
    Check(first.predictedDisplayPeriod == 3 * kPeriod, "3x: the app sees a tripled period");
    Check(first.predictedDisplayTime == slot + 2 * kPeriod, "3x: the app renders for the cycle's last slot");
    Check(runtime.Submissions() == 6, "3x: an engaged frame submits three runtime frames");
    Check(runtime.submitted_times[3] == slot && runtime.submitted_times[4] == slot + kPeriod &&
              runtime.submitted_times[5] == slot + 2 * kPeriod,
          "3x: slots k, k + 1 and k + 2 in order");
    Check(!IsAppImage(runtime.submitted_swapchains[3]) && !IsAppImage(runtime.submitted_swapchains[4]) &&
              IsAppImage(runtime.submitted_swapchains[5]),
          "3x: two generated frames, then the real frame");
    Check(runtime.submitted_swapchains[3][0] != runtime.submitted_swapchains[4][0],
          "3x: each generated frame has its own output swapchain");
    Check(g_creates == 4, "3x: two output sets of two views");

    app.Frame();
    Check(gpu.tuning.generated == 2 && std::abs(gpu.tuning.fractions[0] - 1.0f / 3.0f) < 1e-4f &&
              std::abs(gpu.tuning.fractions[1] - 2.0f / 3.0f) < 1e-4f,
          "3x: interpolation at one and two thirds");
    Check(gpu.last[0].outputs.size() == 2, "3x: one execute writes both generated frames");
    Check(presenter.Status().multiplier == 3 && !presenter.Status().automatic, "3x: status reports the multiplier");
    Check(presenter.OsdText().find("3x") != std::string::npos, "3x: the OSD shows the multiplier");
    Check(!runtime.ordering_violation && !g_release_violation, "3x: runtime and image calls stayed ordered");
}

void TestQuadExtrapolation() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    StartPresenter(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, kFormat, kAppUsage, FrameGenMultiplier::k4);
    App app(presenter, runtime);
    for (int i = 0; i < 3; ++i) app.Frame();
    const XrTime slot = runtime.next_display.load();
    const XrFrameState first = app.Frame();
    Check(first.predictedDisplayPeriod == 4 * kPeriod && first.predictedDisplayTime == slot + 3 * kPeriod,
          "4x: the app renders for the fourth slot");
    Check(runtime.Submissions() == 7, "4x: an engaged frame submits four runtime frames");
    for (int i = 3; i < 7; ++i) {
        Check(IsAppImage(runtime.submitted_swapchains[i]), "4x: nothing extrapolated yet repeats the real frame");
    }
    app.Frame();
    Check(!IsAppImage(runtime.submitted_swapchains[7]) && !IsAppImage(runtime.submitted_swapchains[8]) &&
              !IsAppImage(runtime.submitted_swapchains[9]) && IsAppImage(runtime.submitted_swapchains[10]),
          "4x: three extrapolated frames, then the real frame");
    for (int i = 7; i < 11; ++i) {
        Check(runtime.submitted_times[i] == slot + (i - 3) * kPeriod, "4x: one slot per refresh");
    }
    Check(gpu.tuning.generated == 3 && std::abs(gpu.tuning.fractions[0] - 0.25f) < 1e-4f &&
              std::abs(gpu.tuning.fractions[1] - 0.5f) < 1e-4f && std::abs(gpu.tuning.fractions[2] - 0.75f) < 1e-4f,
          "4x: extrapolation one, two and three refreshes past the real frame");
    Check(!runtime.ordering_violation && !g_release_violation, "4x: runtime and image calls stayed ordered");
}

void TestOutputsKeptAcrossMultipliers() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    StartPresenter(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, kFormat, kAppUsage, FrameGenMultiplier::k3);
    App app(presenter, runtime);
    for (int i = 0; i < 6; ++i) app.Frame();
    Check(g_creates == 4, "outputs: two sets of two views at 3x");
    FrameGenResolvedSettings settings;
    settings.enabled = true;
    settings.synthesis_mode = FrameGenSynthesisMode::kExtrapolate;
    settings.multiplier = FrameGenMultiplier::k2;
    presenter.Configure(settings);
    for (int i = 0; i < 6; ++i) app.Frame();
    settings.multiplier = FrameGenMultiplier::k3;
    presenter.Configure(settings);
    for (int i = 0; i < 6; ++i) app.Frame();
    Check(g_creates == 4, "outputs: stepping down and back up reallocates nothing");
    Check(!runtime.ordering_violation && !g_release_violation, "outputs: calls stayed ordered");
}

// Edge fill: the views of a submission shown from output images widened by
// `margins` (the game's views: ±0.8 rad, 1600 x 1600): each image whole, its
// field of view the game's carried on across the margins at the game's
// pixel spacing, and no depth.
bool ShowsFilled(const std::vector<XrCompositionLayerProjectionView>& views, const FrameGenEdgeMargins& margins) {
    const double spacing = (std::tan(0.8) - std::tan(-0.8)) / 1600.0;
    for (const XrCompositionLayerProjectionView& view : views) {
        const XrRect2Di& rect = view.subImage.imageRect;
        const double tl = std::tan(double(view.fov.angleLeft)), tr = std::tan(double(view.fov.angleRight));
        const double tu = std::tan(double(view.fov.angleUp)), td = std::tan(double(view.fov.angleDown));
        if (rect.offset.x != 0 || rect.offset.y != 0 ||
            rect.extent.width != static_cast<std::int32_t>(1600 + margins.left + margins.right) ||
            rect.extent.height != static_cast<std::int32_t>(1600 + margins.up + margins.down) ||
            std::abs((tr - tl) / rect.extent.width - spacing) > 1e-6 * spacing * 10 ||
            std::abs((tu - td) / rect.extent.height - spacing) > 1e-6 * spacing * 10 ||
            std::abs(tl - (std::tan(-0.8) - margins.left * spacing)) > 1e-5 ||
            std::abs(tu - (std::tan(0.8) + margins.up * spacing)) > 1e-5 || view.next) {
            return false;
        }
    }
    return !views.empty();
}

// The margins an output image gets for the test app's views: as asked
// (FrameGenEdgeFillMargins), each rounded up to whole 32-pixel tiles.
FrameGenEdgeMargins TestAppMargins() {
    FrameGenEdgeMargins margins =
        FrameGenEdgeFillMargins({-0.8f, 0.8f, 0.8f, -0.8f}, {1600, 1600}, kFrameGenEdgeFillHorizontalDegrees,
                                kFrameGenEdgeFillVerticalDegrees);
    for (std::uint32_t* margin : {&margins.left, &margins.right, &margins.up, &margins.down}) {
        *margin = (*margin + 31) / 32 * 32;
    }
    return margins;
}

// Edge fill's margins: degrees past each edge at the frame's own pixel
// spacing (the outer edge of a wide view needs far more pixels than its inner
// one), the widened field of view exactly what the margins' pixels show,
// within half the frame and the largest image; the research switch's values.
void TestEdgeFillMargins() {
    // A Pimax Crystal Super left eye (round 1): 63.5 degrees out, 51.5 in,
    // 58.7 up and down, 6240 x 6280.
    constexpr double kDegree = 3.14159265358979323846 / 180.0;
    const FrameGenFov pimax{static_cast<float>(-63.5 * kDegree), static_cast<float>(51.5 * kDegree),
                            static_cast<float>(58.7 * kDegree), static_cast<float>(-58.7 * kDegree)};
    const FrameGenExtent extent{6240, 6280};
    const FrameGenEdgeMargins margins = FrameGenEdgeFillMargins(pimax, extent, 3.0f, 1.5f);
    Check(margins.left > 2 * margins.right && margins.up == margins.down && margins.up > 0,
          "edge fill margins: the outer edge needs the widest margin (" + std::to_string(margins.left) + "/" +
              std::to_string(margins.right) + "/" + std::to_string(margins.up) + ")");
    const FrameGenFov widened = FrameGenEdgeFillFov(pimax, extent, margins);
    Check(widened.left <= pimax.left - 3.0f * kDegree + 1e-4 && widened.left > pimax.left - 3.3f * kDegree &&
              widened.right >= pimax.right + 3.0f * kDegree - 1e-4 && widened.up >= pimax.up + 1.5f * kDegree - 1e-4 &&
              widened.down <= pimax.down - 1.5f * kDegree + 1e-4,
          "edge fill margins: each edge reaches its degrees, no more than a pixel past them");
    const double spacing = (std::tan(double(pimax.right)) - std::tan(double(pimax.left))) / extent.width;
    const double widened_spacing = (std::tan(double(widened.right)) - std::tan(double(widened.left))) /
                                   (extent.width + margins.left + margins.right);
    Check(std::abs(widened_spacing / spacing - 1.0) < 1e-5, "edge fill margins: the margins keep the frame's pixel spacing");
    Check(!FrameGenEdgeFillMargins(pimax, extent, 0.0f, 0.0f).Any(), "edge fill margins: none for no degrees");
    Check(!FrameGenEdgeFillMargins({0.5f, -0.5f, 0.5f, -0.5f}, extent, 3.0f, 3.0f).Any(),
          "edge fill margins: none for a field of view that is not one");
    const FrameGenEdgeMargins capped = FrameGenEdgeFillMargins(pimax, {16000, 16000}, 15.0f, 15.0f);
    Check(16000 + capped.left + capped.right <= kFrameGenEdgeFillMaxExtent &&
              16000 + capped.up + capped.down <= kFrameGenEdgeFillMaxExtent,
          "edge fill margins: the image fits the largest texture");
    const FrameGenEdgeMargins halved = FrameGenEdgeFillMargins({-1.4f, 1.4f, 1.4f, -1.4f}, {100, 100}, 15.0f, 15.0f);
    Check(halved.left <= 50 && halved.up <= 50, "edge fill margins: no wider than half the frame");
    Check(ParseFrameGenEdgeFillDegrees("4") == std::array<float, 2>{4.0f, 4.0f} &&
              ParseFrameGenEdgeFillDegrees("4,2.5") == std::array<float, 2>{4.0f, 2.5f} &&
              !ParseFrameGenEdgeFillDegrees("") && !ParseFrameGenEdgeFillDegrees("20") &&
              !ParseFrameGenEdgeFillDegrees("-1,2") && !ParseFrameGenEdgeFillDegrees("on"),
          "edge fill margins: the research switch's values");
}

// Edge fill on the frames written inline (Interpolate at 2x): generated
// frames go out in output images wider than the game's by a margin each
// side, the frame placed at the margins' corner (FrameGenImage::content),
// submitted with the field of view widened to match and without the game's
// depth; the game's own frames are as it submitted them. Without a backend
// that fills margins, or turned off live, the outputs are the game's size.
void TestEdgeFill() {
    const FrameGenEdgeMargins asked =
        FrameGenEdgeFillMargins({-0.8f, 0.8f, 0.8f, -0.8f}, {1600, 1600}, kFrameGenEdgeFillHorizontalDegrees,
                                kFrameGenEdgeFillVerticalDegrees);
    // 3 degrees past tan 1.03 at 1600 px across tangents 2.06: ~88 px; 1.5
    // degrees vertically ~43 px.
    Check(asked.left == asked.right && asked.up == asked.down && asked.left >= 80 && asked.left <= 96 &&
              asked.up >= 38 && asked.up <= 48,
          "edge fill: margins for the test view (" + std::to_string(asked.left) + ", " + std::to_string(asked.up) + ")");
    FrameGenResolvedSettings settings;
    settings.enabled = true;
    settings.synthesis_mode = FrameGenSynthesisMode::kInterpolate;
    settings.multiplier = FrameGenMultiplier::k2;
    settings.edge_fill = true;
    {
        // A backend that cannot fill margins: outputs at the frame's size.
        FrameGenPresenter presenter;
        GpuLog gpu;
        Runtime runtime;
        StartPresenter(presenter, gpu, FrameGenSynthesisMode::kInterpolate);
        presenter.Configure(settings);
        App app(presenter, runtime);
        for (int i = 0; i < 6; ++i) app.Frame();
        Check(g_creates == 2 && g_create_sizes[0] == std::make_pair(1600u, 1600u),
              "edge fill: without the backend's support the outputs are the frame's size");
        Check(!gpu.last.empty() && gpu.last[0].outputs[0].content.x == 0 && gpu.last[0].outputs[0].content.y == 0,
              "edge fill: without the backend's support the frame fills its output");
    }
    FrameGenPresenter presenter;
    GpuLog gpu;
    gpu.edge_fill = true;
    Runtime runtime;
    StartPresenter(presenter, gpu, FrameGenSynthesisMode::kInterpolate);
    presenter.Configure(settings);
    App app(presenter, runtime);
    for (int i = 0; i < 6; ++i) app.Frame();
    const FrameGenEdgeMargins margins = TestAppMargins();
    Check(g_creates == 2 && g_create_sizes[0].first == 1600 + margins.left + margins.right &&
              g_create_sizes[0].second == 1600 + margins.up + margins.down,
          "edge fill: each eye's output is the frame and its margins (" + std::to_string(g_create_sizes[0].first) + "x" +
              std::to_string(g_create_sizes[0].second) + ")");
    Check(!gpu.last.empty() && gpu.last[0].outputs[0].content.x == static_cast<std::int32_t>(margins.left) &&
              gpu.last[0].outputs[0].content.y == static_cast<std::int32_t>(margins.up) &&
              gpu.last[0].outputs[0].rect.extent.width == static_cast<std::int32_t>(g_create_sizes[0].first) &&
              gpu.last[1].outputs[0].content.x == static_cast<std::int32_t>(margins.left),
          "edge fill: the backend is told where the frame lies in its output");
    std::size_t generated = 0, real = 0;
    {
        std::scoped_lock lock(g_xr_mutex);
        for (std::size_t i = 0; i < runtime.submitted_views.size(); ++i) {
            const auto& views = runtime.submitted_views[i];
            if (views.empty()) continue;
            if (IsAppImage(runtime.submitted_swapchains[i])) {
                ++real;
                Check(views[0].fov.angleLeft == -0.8f && views[0].subImage.imageRect.extent.width == 1600,
                      "edge fill: the game's own frames keep its field of view");
            } else {
                ++generated;
                Check(ShowsFilled(views, margins) && !runtime.submitted_depth[i],
                      "edge fill: a generated frame is shown widened across its margins, without depth");
            }
        }
    }
    Check(generated >= 2 && real >= 2, "edge fill: generated and real frames were shown");
    // A frame the backend copied in (its margin not drawn: the copy fallback)
    // is shown from its own region with the game's field of view: what the
    // margin holds never reaches the runtime.
    gpu.edges_filled = false;
    std::size_t before = 0;
    {
        std::scoped_lock lock(g_xr_mutex);
        before = runtime.submitted_views.size();
    }
    for (int i = 0; i < 4; ++i) app.Frame();
    std::size_t unfilled = 0;
    {
        std::scoped_lock lock(g_xr_mutex);
        for (std::size_t i = before; i < runtime.submitted_views.size(); ++i) {
            const auto& views = runtime.submitted_views[i];
            if (views.empty() || IsAppImage(runtime.submitted_swapchains[i])) continue;
            ++unfilled;
            for (const XrCompositionLayerProjectionView& view : views) {
                const XrRect2Di& rect = view.subImage.imageRect;
                Check(rect.offset.x == static_cast<std::int32_t>(margins.left) &&
                          rect.offset.y == static_cast<std::int32_t>(margins.up) && rect.extent.width == 1600 &&
                          rect.extent.height == 1600 && view.fov.angleLeft == -0.8f && view.fov.angleRight == 0.8f &&
                          view.fov.angleUp == 0.8f && view.fov.angleDown == -0.8f,
                      "edge fill: a frame copied in is shown from its own region with the game's field of view");
            }
        }
    }
    Check(unfilled >= 2, "edge fill: frames copied in were shown");
    gpu.edges_filled = true;
    // Off while running: the next frames' outputs are the frame's size again.
    settings.edge_fill = false;
    presenter.Configure(settings);
    for (int i = 0; i < 4; ++i) app.Frame();
    Check(g_creates == 4 && g_create_sizes[2] == std::make_pair(1600u, 1600u),
          "edge fill: turned off, the outputs are made anew at the frame's size (" + std::to_string(g_creates) + ")");
    Check(gpu.last[0].outputs[0].content.x == 0 && gpu.last[0].outputs[0].rect.extent.width == 1600,
          "edge fill: turned off, the frame fills its output");
    Check(!runtime.ordering_violation && !g_release_violation, "edge fill: calls stayed ordered");
}

void TestSubmissionSpacing() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime; // its waits return at once, like PiOpenXR's inside a cycle
    StartPresenter(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, kFormat, kAppUsage, FrameGenMultiplier::k3);
    App app(presenter, runtime);
    for (int i = 0; i < 3; ++i) app.Frame();
    const std::size_t first = runtime.Submissions();
    for (int i = 0; i < 4; ++i) app.Frame();
    const auto minimum = std::chrono::nanoseconds(kPeriod * 8 / 10);
    bool spaced = true;
    for (std::size_t i = first + 1; i < runtime.submitted_at.size(); ++i) {
        spaced = spaced && runtime.submitted_at[i] - runtime.submitted_at[i - 1] >= minimum;
    }
    Check(spaced, "consecutive engaged submissions are most of a refresh apart");
}

void TestAutomaticMultiplier() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    StartPresenter(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, kFormat, kAppUsage, FrameGenMultiplier::kAuto);
    presenter.SetAutoPolicy(200ms, 500ms, 600ms, 300ms);
    App app(presenter, runtime);
    Check(presenter.Status().automatic && presenter.Status().multiplier == 1,
          "auto starts at full rate: an app that holds the refresh is never slowed");
    for (int i = 0; i < 20; ++i) app.Frame();
    Check(presenter.Status().full_rate && runtime.Submissions() >= 20 && gpu.executes == 0,
          "auto: a fast app passes straight through");
    Check(gpu.captures == 0, "auto: nothing is captured at full rate (" + std::to_string(gpu.captures.load()) + ")");

    // An app slower than 2x can hold steps up.
    auto run = [&](std::chrono::milliseconds duration, std::chrono::milliseconds render) {
        const auto end = std::chrono::steady_clock::now() + duration;
        while (std::chrono::steady_clock::now() < end) {
            const XrFrameState state = app.Wait();
            app.Begin();
            std::this_thread::sleep_for(render);
            app.Release();
            Check(XR_SUCCEEDED(app.End(state.predictedDisplayTime)), "auto: end");
        }
    };
    // Its thresholds as frame rates (the public status file's): at full rate
    // a step up below 80% of the refresh rate, no step down.
    FrameGenStatus status = presenter.Status();
    Check(status.grid_period_ns > 0, "auto: the grid is known");
    double grid_hz = 1e9 / static_cast<double>(status.grid_period_ns);
    Check(std::abs(status.auto_step_up_below_fps - grid_hz / 1.25) < 0.01 && status.auto_step_down_above_fps == 0.0,
          "auto at full rate: steps up below " + std::to_string(status.auto_step_up_below_fps) + " fps");
    run(1500ms, 30ms);
    Check(presenter.Status().multiplier >= 3, "auto: a slow app steps up to 3x or more");
    // Inline, a probe down needs only five steady seconds at the step; the
    // last step has none above it.
    status = presenter.Status();
    grid_hz = 1e9 / static_cast<double>(status.grid_period_ns);
    const double step = static_cast<double>(status.multiplier);
    Check(std::abs(status.auto_step_up_below_fps - (status.multiplier < 4 ? grid_hz / (1.25 * step) : 0.0)) < 0.01 &&
              std::abs(status.auto_step_down_above_fps - grid_hz / step) < 0.01,
          "auto at " + std::to_string(status.multiplier) + "x: up below " +
              std::to_string(status.auto_step_up_below_fps) + ", down from " +
              std::to_string(status.auto_step_down_above_fps) + " fps");
    Check(status.refreshes_per_real_frame >= 2.0, "auto: a 30 ms frame takes two refreshes or more (" +
                                                      std::to_string(status.refreshes_per_real_frame) + ")");
    Check(app.Frame().predictedDisplayPeriod == presenter.Status().multiplier * kPeriod,
          "auto: the app's period follows the multiplier");

    // A fast app is probed back down, all the way to full rate.
    run(4000ms, 0ms);
    Check(presenter.Status().full_rate && presenter.Status().state == FrameGenState::kActive,
          "auto: an app that holds full refresh runs without generation (" +
              std::string(ToString(presenter.Status().state)) + ", " + presenter.Status().reason + ", " +
              std::to_string(presenter.Status().multiplier) + "x)");
    Check(app.Frame().predictedDisplayPeriod == kPeriod, "auto: full rate passes frames through");
    Check(presenter.OsdText().find("Standby  /  Auto") != std::string::npos && presenter.OsdDescription().badge == "STBY",
          "auto: at full rate the OSD says Auto stands by (" + presenter.OsdText() + ")");

    // Slow again: generation comes back.
    run(1500ms, 20ms); // the fake runtime let the fast phase run thousands of frames a second
    Check(!presenter.Status().full_rate && presenter.Status().multiplier >= 2, "auto: a slower app re-engages");
    Check(!runtime.ordering_violation && !g_release_violation, "auto: calls stayed ordered through changes");
}

// --- threaded presentation --------------------------------------------------------

// Threaded tests run twice: generated frames written together after each
// real frame, then each written just in time (FrameGenGpu::Synthesize).
bool g_jit = false;

void StartThreaded(FrameGenPresenter& presenter, GpuLog& gpu, FrameGenMultiplier multiplier) {
    gpu.threaded = true;
    gpu.jit = g_jit;
    StartPresenter(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, kFormat, kAppUsage, multiplier);
}

double Seconds(std::chrono::steady_clock::duration duration) {
    return std::chrono::duration<double>(duration).count();
}

// MSFS-style pipelining: a main thread waits for frame N + 1 and simulates
// it while the render thread renders frame N. `between` runs on the render
// thread after each end. Returns the frames ended.
int RunPipelined(App& app, std::chrono::milliseconds duration, std::chrono::milliseconds simulate,
                 std::chrono::milliseconds render, const std::function<void(int, const XrFrameState&)>& between = {},
                 std::chrono::steady_clock::duration* longest_gap = nullptr,
                 std::chrono::milliseconds faster_every_other = 0ms) {
    std::mutex mutex;
    std::condition_variable cv;
    std::deque<XrFrameState> ready;
    bool done = false;
    int begun = 0;
    const auto start = std::chrono::steady_clock::now();
    std::thread main_thread([&] {
        for (int i = 0; std::chrono::steady_clock::now() - start < duration; ++i) {
            {
                std::unique_lock lock(mutex);
                cv.wait(lock, [&] { return begun >= i; });
            }
            const XrFrameState state = app.Wait();
            SleepPrecise(std::chrono::steady_clock::now() + simulate);
            std::scoped_lock lock(mutex);
            ready.push_back(state);
            cv.notify_all();
        }
        std::scoped_lock lock(mutex);
        done = true;
        cv.notify_all();
    });
    int ended = 0;
    auto last_end = std::chrono::steady_clock::now();
    if (longest_gap) *longest_gap = {};
    for (;;) {
        XrFrameState state{};
        {
            std::unique_lock lock(mutex);
            cv.wait(lock, [&] { return !ready.empty() || done; });
            if (ready.empty()) break;
            state = ready.front();
            ready.pop_front();
        }
        app.Begin();
        {
            std::scoped_lock lock(mutex);
            ++begun;
            cv.notify_all();
        }
        SleepPrecise(std::chrono::steady_clock::now() + render - (ended % 2 ? faster_every_other : 0ms));
        app.Release();
        Check(XR_SUCCEEDED(app.End(state.predictedDisplayTime)), "pipelined: end");
        const auto now = std::chrono::steady_clock::now();
        if (longest_gap) *longest_gap = std::max(*longest_gap, now - last_end);
        last_end = now;
        if (between) between(ended, state);
        ++ended;
    }
    main_thread.join();
    return ended;
}

void CheckOrderedTimes(const std::vector<Submission>& log, const std::string& what) {
    for (std::size_t i = 1; i < log.size(); ++i) {
        Check(log[i].time > log[i - 1].time,
              what + ": display times only move forward (submission " + std::to_string(i) + " of " +
                  std::to_string(log.size()) + ": " + std::to_string(log[i - 1].time) + " then " +
                  std::to_string(log[i].time) + (IsAppImage(log[i - 1].swapchains) ? ", real" : ", generated") +
                  (IsAppImage(log[i].swapchains) ? " then real)" : " then generated)"));
    }
}

void TestThreadedExtrapolation() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    StartThreaded(presenter, gpu, FrameGenMultiplier::k3);
    App app(presenter, runtime);
    for (int i = 0; i < 3; ++i) app.Frame();
    Check(!presenter.Status().threaded, "threaded: frames pass through before engagement");

    const std::size_t first = runtime.Submissions();
    const auto start = std::chrono::steady_clock::now();
    int frames = 0;
    XrFrameState state{};
    while (std::chrono::steady_clock::now() - start < 1200ms) {
        state = app.Wait();
        app.Begin();
        std::this_thread::sleep_for(4ms);
        app.Release();
        Check(XR_SUCCEEDED(app.End(state.predictedDisplayTime)), "threaded: end");
        ++frames;
    }
    const double elapsed = Seconds(std::chrono::steady_clock::now() - start);
    const FrameGenStatus status = presenter.Status();
    Check(status.threaded && status.state == FrameGenState::kActive, "threaded: presents from its own thread");
    Check(state.predictedDisplayPeriod == 3 * kPeriod, "threaded: the app sees a tripled period");
    const auto log = runtime.Snapshot();
    std::size_t real = 0, generated = 0;
    for (std::size_t i = first + 20; i < log.size(); ++i) {
        (IsAppImage(log[i].swapchains) ? real : generated) += 1;
    }
    const double share = static_cast<double>(real) / static_cast<double>(real + generated);
    Check(share > 0.25 && share < 0.42, "threaded: one real frame in three refreshes (" + std::to_string(share) + ")");
    const double refresh = 1e9 / static_cast<double>(kPeriod);
    const double output = static_cast<double>(log.size() - first) / elapsed;
    Check(output > refresh * 0.85, "threaded: every refresh gets a frame (" + std::to_string(output) + " fps)");
    Check(frames / elapsed > refresh / 3 * 0.8 && frames / elapsed < refresh / 3 * 1.15,
          "threaded: the app runs at a third of the refresh (" + std::to_string(frames / elapsed) + " fps)");
    CheckOrderedTimes(log, "threaded");
    Check(status.distinct_fps > 0.8 * status.output_fps && status.distinct_fps <= status.output_fps + 1.0,
          "threaded: a steady app shows a new frame each refresh (" + std::to_string(status.distinct_fps) + " of " +
              std::to_string(status.output_fps) + " fps)");
    Check(gpu.executes > frames / 2, "threaded: frames are generated from the real frames");
    const auto stop_start = std::chrono::steady_clock::now();
    presenter.Stop();
    Check(std::chrono::steady_clock::now() - stop_start < 500ms, "threaded: stop ends the presenter thread promptly");
    Check(!runtime.ordering_violation && !g_release_violation, "threaded: runtime and image calls stayed ordered");
}

// Dynamic: an MSFS-like pipelined game that could do about 45 fps is not held
// at 30 (3x) or 45 with misses (2x); it runs at its own rate, varying frame to
// frame, and generated frames fill every refresh between its frames.
void TestThreadedDynamic() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    StartThreaded(presenter, gpu, FrameGenMultiplier::kDynamic);
    App app(presenter, runtime);
    app.end_offset_periods = 1;
    // Standing by first: a game at about half the refresh rate engages
    // after a short run (QuickDynamic).
    RunPipelined(app, 900ms, 16ms, 26ms, {}, nullptr, 8ms);
    Check(presenter.Status().threaded && !presenter.Status().standby, "dynamic: engages below the refresh rate");
    const std::size_t first = runtime.Submissions();
    const auto start = std::chrono::steady_clock::now();
    std::chrono::steady_clock::duration gap{};
    int max_generated = 0;
    // Render alternates 26 and 18 ms: refreshes per real frame alternate too.
    const int frames = RunPipelined(
        app, 1500ms, 16ms, 26ms,
        [&](int frame, const XrFrameState& state) {
            max_generated = std::max<int>(max_generated, gpu.tuning.generated);
            if (frame >= 10) {
                // Paced like a runtime paces it: told the refresh period.
                Check(state.predictedDisplayPeriod == kPeriod,
                      "dynamic: the app is told the refresh period (" + std::to_string(state.predictedDisplayPeriod) +
                          ")");
            }
        },
        &gap, 8ms);
    const double elapsed = Seconds(std::chrono::steady_clock::now() - start);
    const double refresh = 1e9 / static_cast<double>(kPeriod);
    const FrameGenStatus status = presenter.Status();
    Check(status.threaded && status.dynamic && status.state == FrameGenState::kActive,
          "dynamic: presents from its own thread");
    Check(presenter.OsdText().find("Dynamic") != std::string::npos, "dynamic: the OSD says Dynamic");
    Check(frames / elapsed > refresh / 3 * 1.15,
          "dynamic: the app is not held to a third of the refresh (" + std::to_string(frames / elapsed) + " fps)");
    const auto log = runtime.Snapshot();
    Check(static_cast<double>(log.size() - first) / elapsed > refresh * 0.85,
          "dynamic: every refresh gets a frame (" + std::to_string((log.size() - first) / elapsed) + " fps)");
    std::size_t real = 0, generated = 0;
    for (std::size_t i = first + 20; i < log.size(); ++i) {
        (IsAppImage(log[i].swapchains) ? real : generated) += 1;
    }
    const double share = static_cast<double>(real) / static_cast<double>(real + generated);
    Check(share > 0.36 && share < 0.6, "dynamic: real frames fill the refreshes they reach (" + std::to_string(share) + ")");
    Check(status.distinct_fps > 0.8 * status.output_fps,
          "dynamic: refreshes show new frames (" + std::to_string(status.distinct_fps) + " of " +
              std::to_string(status.output_fps) + " fps)");
    Check(gpu.executes > frames / 2, "dynamic: frames are generated from the real frames");
    Check(max_generated >= 1 && max_generated <= 3,
          "dynamic: at most two generated frames and a spare per real frame (" + std::to_string(max_generated) + ")");
    Check(gap < 200ms, "dynamic: no stalls");
    CheckOrderedTimes(log, "dynamic");
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, "dynamic: calls stayed ordered");
}

// Dynamic near the video memory budget: the third set of output images
// (a full headset-resolution swapchain per eye) is freed, not just left
// unused, and nothing submits it afterwards.
void TestDynamicFreesOutputsNearBudget() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    StartThreaded(presenter, gpu, FrameGenMultiplier::kDynamic);
    App app(presenter, runtime);
    // About 31 fps: standing by at first, then three refreshes per real
    // frame, two generated frames and a spare.
    RunPipelined(app, 900ms, 26ms, 32ms);
    Check(presenter.Status().threaded && !presenter.Status().standby, "memory: dynamic engaged");
    RunPipelined(app, 1200ms, 26ms, 32ms);
    int creates = 0;
    {
        std::scoped_lock lock(g_xr_mutex);
        creates = g_creates;
    }
    Check(creates == 6, "memory: three sets of two views at a third of the refresh (" + std::to_string(creates) + ")");
    gpu.memory_pressure = true;
    const auto start = std::chrono::steady_clock::now();
    const std::size_t first = runtime.Submissions();
    RunPipelined(app, 1500ms, 26ms, 32ms);
    const double elapsed = Seconds(std::chrono::steady_clock::now() - start);
    std::size_t destroyed = 0;
    {
        std::scoped_lock lock(g_xr_mutex);
        destroyed = g_destroyed.size();
        creates = g_creates;
    }
    Check(destroyed == 2, "memory: near the budget the third set is freed (" + std::to_string(destroyed) + " destroyed)");
    Check(creates == 6, "memory: nothing is made again");
    Check(!runtime.used_destroyed, "memory: a freed output swapchain is never submitted");
    const double refresh = 1e9 / static_cast<double>(kPeriod);
    Check(static_cast<double>(runtime.Submissions() - first) / elapsed > refresh * 0.85,
          "memory: every refresh still gets a frame");
    Check(presenter.Status().threaded && presenter.Status().dynamic, "memory: still presenting dynamically");

    // The budget grows back: after the delay the third set returns.
    presenter.SetMemoryRecoveryDelay(300ms);
    gpu.memory_pressure = false;
    int max_generated = 0;
    RunPipelined(app, 1500ms, 26ms, 32ms,
                 [&](int, const XrFrameState&) { max_generated = std::max<int>(max_generated, gpu.tuning.generated); });
    {
        std::scoped_lock lock(g_xr_mutex);
        creates = g_creates;
    }
    Check(creates == 8, "memory: with room again the third set is made again (" + std::to_string(creates) + " created)");
    Check(max_generated == 3, "memory: three generated frames per real frame again (" + std::to_string(max_generated) + ")");
    Check(!runtime.used_destroyed, "memory: the freed swapchains stay unused");
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, "memory: calls stayed ordered");
}

// A game frame far later than its slot leaves the presenter thread showing
// its last frame again: those refreshes are submitted, but they are not
// distinct frames, which is what the OSD reports.
void TestThreadedRepeatsAreNotDistinct() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    StartThreaded(presenter, gpu, FrameGenMultiplier::k2);
    App app(presenter, runtime);
    for (int i = 0; i < 3; ++i) app.Frame();
    auto frame = [&](std::chrono::milliseconds work) {
        const XrFrameState state = app.Wait();
        app.Begin();
        std::this_thread::sleep_for(work);
        app.Release();
        Check(XR_SUCCEEDED(app.End(state.predictedDisplayTime)), "repeats: end");
    };
    const auto start = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() - start < 600ms) frame(4ms);
    frame(250ms); // over twenty refreshes with nothing new to show
    for (int i = 0; i < 4; ++i) frame(4ms);
    const FrameGenStatus status = presenter.Status();
    Check(status.threaded && status.output_fps > 0.0 && status.distinct_fps < 0.9 * status.output_fps,
          "repeats: refreshes showing the last frame again are not counted as new frames (" +
              std::to_string(status.distinct_fps) + " of " + std::to_string(status.output_fps) + " fps)");
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, "repeats: runtime and image calls stayed ordered");
}

void TestThreadedPipelinedApp() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    StartThreaded(presenter, gpu, FrameGenMultiplier::k3);
    App app(presenter, runtime);
    for (int i = 0; i < 3; ++i) app.Frame();
    // Simulation and rendering each take 20+ ms but overlap, as in MSFS: the
    // app can hold 3x (33 ms) only if its next wait is not held behind the
    // current frame's generated slots.
    const std::size_t first = runtime.Submissions();
    const auto start = std::chrono::steady_clock::now();
    const int frames = RunPipelined(app, 1500ms, 20ms, 22ms);
    const double elapsed = Seconds(std::chrono::steady_clock::now() - start);
    const double refresh = 1e9 / static_cast<double>(kPeriod);
    Check(presenter.Status().threaded, "pipelined: presents from its own thread");
    Check(frames / elapsed > refresh / 3 * 0.8,
          "pipelined: the app keeps its overlap and holds a third of the refresh (" + std::to_string(frames / elapsed) +
              " fps)");
    const auto log = runtime.Snapshot();
    Check(static_cast<double>(log.size() - first) / elapsed > refresh * 0.85, "pipelined: every refresh gets a frame");
    CheckOrderedTimes(log, "pipelined");
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, "pipelined: runtime and image calls stayed ordered");
}

// Defined with the just-in-time and Dynamic tests further on.
void StartJit(FrameGenPresenter& presenter, GpuLog& gpu, FrameGenSynthesisMode mode, FrameGenMultiplier multiplier,
              App*& app_out, Runtime& runtime, std::unique_ptr<App>& app, Logger* logger);
int RunWork(App& app, std::chrono::milliseconds duration, const std::vector<std::chrono::microseconds>& work,
            const std::function<bool(const XrFrameState&)>& each);
void EngageDynamic(FrameGenPresenter& presenter, App& app, const std::string& name);
std::vector<std::chrono::microseconds> PeriodsOfWork(XrDuration period, double periods);

// As SessionLog (further on): a session log of its own in the temporary
// folder, here read back for its presenter-thread summaries.
struct HorizonLog {
    std::filesystem::path directory;
    std::unique_ptr<Logger> logger{std::make_unique<Logger>()};

    explicit HorizonLog(const std::string& name)
        : directory(std::filesystem::temp_directory_path() /
                    ("vectorxr-presenter-horizon-" + std::to_string(GetCurrentProcessId()) + "-" + name)) {
        std::error_code ignored;
        std::filesystem::remove_all(directory, ignored);
        logger->Initialize(directory / "session.log");
    }
    ~HorizonLog() {
        logger.reset();
        std::error_code ignored;
        std::filesystem::remove_all(directory, ignored);
    }
    // The log so far, flushed. The logger stays: a presenter still running
    // (or stopped later) writes to it, and one destroyed under it was used
    // after its end (SessionLog::Lines).
    std::vector<std::string> Summaries() {
        const std::filesystem::path path = logger->ActiveLogPath();
        logger->FlushAtProcessExit();
        std::ifstream file(path);
        std::vector<std::string> lines;
        for (std::string line; std::getline(file, line);) {
            if (line.find("Frame Generation: multiplier=") != std::string::npos &&
                line.find("threaded=1") != std::string::npos) {
                lines.push_back(line);
            }
        }
        return lines;
    }
};

// A session log of its own in the temporary folder (not beside this
// executable: on a worktree whose build is the installed layer that is the
// active layer folder), read back once the presenter has stopped.
struct SessionLog {
    std::filesystem::path directory;
    std::unique_ptr<Logger> logger{std::make_unique<Logger>()};
    std::filesystem::path path; // the log, once Lines closed it

    explicit SessionLog(const std::string& name)
        : directory(std::filesystem::temp_directory_path() /
                    ("vectorxr-presenter-test-log-" + std::to_string(GetCurrentProcessId()) + "-" + name)) {
        std::error_code ignored;
        std::filesystem::remove_all(directory, ignored);
        logger->Initialize(directory / "session.log");
    }
    ~SessionLog() {
        logger.reset();
        std::error_code ignored;
        std::filesystem::remove_all(directory, ignored);
    }
    // The lines holding `text` in the log so far, flushed. The logger stays
    // until the SessionLog goes: this used to destroy it, and a test that
    // read its log before stopping its presenter (TestRuntimeHalvingPush)
    // left the presenter writing its session summary through a destroyed
    // logger: one run in a few ended in "resource deadlock would occur" from
    // its mutex, or an access violation.
    std::vector<std::string> Lines(const std::string& text) {
        path = logger->ActiveLogPath();
        logger->FlushAtProcessExit();
        std::ifstream file(path);
        std::vector<std::string> lines;
        for (std::string line; std::getline(file, line);) {
            if (line.find(text) != std::string::npos) lines.push_back(line);
        }
        return lines;
    }
};

// A summary's "key=low/high" (or "key=value": both the same); none when
// missing or "-".
std::optional<std::pair<double, double>> SummaryValues(const std::string& line, const std::string& key) {
    const std::size_t at = line.find(", " + key + "=");
    if (at == std::string::npos) return std::nullopt;
    const std::string value = line.substr(at + key.size() + 3);
    const auto digit = [&](std::size_t i) { return i < value.size() && value[i] >= '0' && value[i] <= '9'; };
    if (!digit(0) && !(value.size() > 1 && value[0] == '-' && digit(1))) return std::nullopt;
    std::size_t used = 0;
    const double low = std::stod(value, &used);
    if (used >= value.size() || value[used] != '/') return std::make_pair(low, low);
    return std::make_pair(low, std::stod(value.substr(used + 1)));
}

// The summary says how far past the runtime's own prediction the game is
// told to render (Frame Generation's share of its pose horizon), how much
// that changes from one game frame to the next, the lead told and the time
// the game's frames had to spare: Star Citizen's cockpit shook in Dynamic
// only, where the horizon varies by up to a refresh (2026-10-13), and the
// summaries could not show it. At a fixed 2x a game holding it is released
// on its refresh: the horizon is the lead's, and steady.
void TestHorizonTelemetryFixed() {
    for (const FrameGenSynthesisMode mode : {FrameGenSynthesisMode::kExtrapolate, FrameGenSynthesisMode::kInterpolate}) {
        const bool interpolate = mode == FrameGenSynthesisMode::kInterpolate;
        const std::string name = std::string("horizon 2x ") + (interpolate ? "interpolate" : "extrapolate");
        HorizonLog log(interpolate ? "fixed-interpolate" : "fixed-extrapolate");
        FrameGenPresenter presenter;
        GpuLog gpu;
        Runtime runtime;
        runtime.paced = true;
        std::unique_ptr<App> owned;
        App* app = nullptr;
        StartJit(presenter, gpu, mode, FrameGenMultiplier::k2, app, runtime, owned, log.logger.get());
        FrameGenLeadPolicy policy;
        policy.probe_after = 600s; // no probes: the lead holds while measured
        policy.ring_ceiling = false; // pins the lead policy's own moves; the ring ceiling has its own tests
        presenter.SetLeadPolicy(policy);
        // Windows of about 45 game frames, whose 95th percentile is not their
        // largest: a 300 ms window holds 13, and one late wake-up beside the
        // policy tests made its largest 1.9 ms (0.17 of a refresh).
        presenter.SetSummaryInterval(1000ms);
        app->end_offset_periods = 1; // as Star Citizen ends its frames
        for (int i = 0; i < 3; ++i) app->Frame();
        const auto work = PeriodsOfWork(kPeriod, 1.2);
        RunWork(*app, 1500ms, work, {});
        // The leads told from here on (read as each wait returns): the last
        // summary's window lies within.
        std::uint32_t low = std::numeric_limits<std::uint32_t>::max();
        std::uint32_t high = 0;
        app->before_begin = [&] {
            const std::uint32_t lead = presenter.Status().lead_slots;
            low = std::min(low, lead);
            high = std::max(high, lead);
        };
        RunWork(*app, 2100ms, work, {});
        app->before_begin = nullptr;
        presenter.Stop();
        Check(!runtime.ordering_violation && !g_release_violation, name + ": calls stayed ordered");
        const std::vector<std::string> summaries = log.Summaries();
        Check(!summaries.empty(), name + ": summaries while engaged");
        if (summaries.empty()) continue;
        const std::string& last = summaries.back();
        const auto lead_avg = SummaryValues(last, "leadAvg");
        const auto lead_max = SummaryValues(last, "leadMax");
        const auto ahead = SummaryValues(last, "gameAheadMs");
        const auto jitter = SummaryValues(last, "aheadJitterMs");
        const auto slack = SummaryValues(last, "endSlackMs");
        Check(lead_avg && lead_max && ahead && jitter && slack, name + ": the summary has all five fields (" + last + ")");
        if (!lead_avg || !lead_max || !ahead || !jitter || !slack) continue;
        const double period_ms = static_cast<double>(kPeriod) / 1e6;
        std::cerr << "  " << name << ": leads " << low << "-" << high << ", leadAvg " << lead_avg->first << ", leadMax "
                  << lead_max->first << ", gameAheadMs " << ahead->first << "/" << ahead->second << ", aheadJitterMs "
                  << jitter->first << "/" << jitter->second << " (p95 " << jitter->second / period_ms
                  << " refreshes), endSlackMs " << slack->first << "/" << slack->second << std::endl;
        Check(lead_avg->first >= low - 1e-9 && lead_avg->first <= high + 1e-9,
              name + ": leadAvg is among the leads told (" + std::to_string(low) + "-" + std::to_string(high) + ", " +
                  last + ")");
        // A lead raised after the last summary (a late frame on a busy
        // machine) is not in its window: exact only while the lead held.
        Check(low == high ? lead_max->first == static_cast<double>(high)
                          : lead_max->first >= low && lead_max->first <= high,
              name + ": leadMax is the largest lead told (" + std::to_string(low) + "-" + std::to_string(high) + ", " +
                  last + ")");
        Check(std::abs(ahead->first - lead_avg->first * period_ms) <= 1.1 * period_ms,
              name + ": the game renders about the lead past the runtime's own prediction (" + last + ")");
        Check(jitter->second <= 0.15 * period_ms,
              name + ": released on its refresh, the horizon holds from frame to frame (" + last + ")");
        Check(slack->first <= slack->second, name + ": endSlackMs is 10th percentile/median (" + last + ")");
        // The horizon told past the refresh the presenter thread was at, in
        // every window, and how many frames were told each lead.
        const auto told = SummaryValues(last, "toldAheadMs");
        Check(told && told->first > 0.0 && told->first <= told->second &&
                  std::abs(told->first - lead_avg->first * period_ms) <= 1.5 * period_ms,
              name + ": toldAheadMs is about the lead told (" + last + ")");
        const std::size_t hist = last.find(", leadHist=");
        Check(hist != std::string::npos && last.find(std::to_string(high) + ":", hist) != std::string::npos,
              name + ": leadHist counts the leads told (" + last + ")");
    }
}

// Dynamic releases a game's wait as soon as it asks, anywhere in a refresh:
// a game asking 1.6 refreshes after its last is released 0, 0.6, 0.2, 0.8
// and 0.4 of a refresh past one, and the horizon it is told to render to
// changes by up to a refresh from one frame to the next (with SteamVR's
// prediction limit, the shake in Star Citizen's cockpit). The summary says
// so, and the game still runs at its own rate (pacing is unchanged).
void TestDynamicHorizonJitterReported() {
    for (const FrameGenSynthesisMode mode : {FrameGenSynthesisMode::kExtrapolate, FrameGenSynthesisMode::kInterpolate}) {
        const bool interpolate = mode == FrameGenSynthesisMode::kInterpolate;
        const std::string name = std::string("horizon dynamic ") + (interpolate ? "interpolate" : "extrapolate");
        HorizonLog log(interpolate ? "dynamic-interpolate" : "dynamic-extrapolate");
        FrameGenPresenter presenter;
        GpuLog gpu;
        Runtime runtime;
        runtime.paced = true;
        std::unique_ptr<App> owned;
        App* app = nullptr;
        StartJit(presenter, gpu, mode, FrameGenMultiplier::kDynamic, app, runtime, owned, log.logger.get());
        presenter.SetDynamicPolicy(GuardDynamic());
        presenter.SetSummaryInterval(300ms);
        EngageDynamic(presenter, *app, name);
        const auto work = PeriodsOfWork(kPeriod, 1.6);
        // The time the game's waits held it: from its frame's end to its
        // next wait's return.
        auto ended = std::chrono::steady_clock::now();
        double held_ms = 0.0;
        app->before_begin = [&] { held_ms += Seconds(std::chrono::steady_clock::now() - ended) * 1000.0; };
        const auto start = std::chrono::steady_clock::now();
        const int frames = RunWork(*app, 1300ms, work, [&](const XrFrameState&) {
            ended = std::chrono::steady_clock::now();
            return false;
        });
        const double rate = frames / Seconds(std::chrono::steady_clock::now() - start);
        app->before_begin = nullptr;
        const bool engaged = presenter.Status().threaded && !presenter.Status().standby;
        presenter.Stop();
        Check(!runtime.ordering_violation && !g_release_violation, name + ": calls stayed ordered");
        Check(engaged, name + ": stays engaged");
        const double period_ms = static_cast<double>(kPeriod) / 1e6;
        const double own_rate = 1000.0 / (1.6 * period_ms);
        const double held = held_ms / std::max(frames, 1) / period_ms;
        // Pacing unchanged: its waits never hold it (a fixed 2x would, 0.4
        // of a refresh a frame), and it runs faster than 2x would hold it
        // (45 fps). Its rate is not held to 90% of its own: beside the policy
        // tests and other builds it ran at 47-55 fps of 56.25.
        Check(held < 0.15, name + ": the game's waits never hold it (" + std::to_string(held) + " refreshes a frame)");
        Check(rate > 1000.0 / (2.0 * period_ms), name + ": the game runs at its own rate, faster than 2x would hold it (" +
                                                     std::to_string(rate) + " of " + std::to_string(own_rate) +
                                                     " fps)");
        const std::vector<std::string> summaries = log.Summaries();
        Check(!summaries.empty(), name + ": summaries while engaged");
        if (summaries.empty()) continue;
        const std::string& last = summaries.back();
        const auto ahead = SummaryValues(last, "gameAheadMs");
        const auto jitter = SummaryValues(last, "aheadJitterMs");
        Check(ahead && jitter, name + ": the summary has the horizon and its jitter (" + last + ")");
        if (!ahead || !jitter) continue;
        std::cerr << "  " << name << ": " << rate << " fps, held " << held << " refreshes a frame, gameAheadMs "
                  << ahead->first << "/" << ahead->second
                  << ", aheadJitterMs " << jitter->first << "/" << jitter->second << " (p95 "
                  << jitter->second / period_ms << " refreshes)" << std::endl;
        Check(jitter->second >= 0.4 * period_ms,
              name + ": the summary shows the horizon moving with where in a refresh the game is released (" + last +
                  ")");
    }
}

// A game slower than four refreshes a frame in Dynamic (Star Citizen at
// 28 fps on Virtual Desktop at 120 Hz: a frame every 4.3 refreshes) is at
// its own pace, not pausing between frames: the summary shows its horizon's
// jitter too. Pairs of frames more than four of Dynamic's told periods (one
// refresh each, 33 ms at 120 Hz) apart were left out as pauses, so its
// summaries printed aheadJitterMs=- throughout.
void TestSlowDynamicHorizonJitterReported() {
    for (const FrameGenSynthesisMode mode : {FrameGenSynthesisMode::kExtrapolate, FrameGenSynthesisMode::kInterpolate}) {
        const bool interpolate = mode == FrameGenSynthesisMode::kInterpolate;
        const std::string name = std::string("horizon slow dynamic ") + (interpolate ? "interpolate" : "extrapolate");
        HorizonLog log(interpolate ? "slow-dynamic-interpolate" : "slow-dynamic-extrapolate");
        FrameGenPresenter presenter;
        GpuLog gpu;
        Runtime runtime;
        runtime.paced = true;
        runtime.period = 1'000'000'000 / 120;
        std::unique_ptr<App> owned;
        App* app = nullptr;
        StartJit(presenter, gpu, mode, FrameGenMultiplier::kDynamic, app, runtime, owned, log.logger.get());
        presenter.SetDynamicPolicy(GuardDynamic());
        // Windows of about 28 game frames (27 pairs), as in the fixed test.
        presenter.SetSummaryInterval(1000ms);
        EngageDynamic(presenter, *app, name);
        const auto start = std::chrono::steady_clock::now();
        const int frames = RunWork(*app, 2100ms, PeriodsOfWork(runtime.period, 4.3), {});
        const double rate = frames / Seconds(std::chrono::steady_clock::now() - start);
        const bool engaged = presenter.Status().threaded && !presenter.Status().standby;
        presenter.Stop();
        Check(!runtime.ordering_violation && !g_release_violation, name + ": calls stayed ordered");
        Check(engaged, name + ": stays engaged");
        const double period_ms = static_cast<double>(runtime.period) / 1e6;
        Check(rate < 1000.0 / (4.0 * period_ms),
              name + ": the game asks less often than every four refreshes (" + std::to_string(rate) + " fps)");
        const std::vector<std::string> summaries = log.Summaries();
        Check(!summaries.empty(), name + ": summaries while engaged");
        if (summaries.empty()) continue;
        const std::string& last = summaries.back();
        const auto ahead = SummaryValues(last, "gameAheadMs");
        const auto jitter = SummaryValues(last, "aheadJitterMs");
        Check(ahead && jitter, name + ": the summary has the horizon and its jitter at the game's pace (" + last + ")");
        if (!ahead || !jitter) continue;
        std::cerr << "  " << name << ": " << rate << " fps, gameAheadMs " << ahead->first << "/" << ahead->second
                  << ", aheadJitterMs " << jitter->first << "/" << jitter->second << " (p95 "
                  << jitter->second / period_ms << " refreshes)" << std::endl;
        // Released 0.3 of a refresh later in one each frame: the horizon
        // moves 0.3 or 0.7 of a refresh from one frame to the next.
        Check(jitter->second >= 0.4 * period_ms,
              name + ": the summary shows the horizon moving with where in a refresh the game is released (" + last +
                  ")");
    }
}

// Interpolate presents from the presenter thread too: each real frame is
// shown after the frames interpolated between it and the previous one, at
// the display time it was rendered for, and the game keeps its overlap.
void TestThreadedInterpolation() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    gpu.threaded = true;
    Runtime runtime;
    runtime.paced = true;
    StartPresenter(presenter, gpu, FrameGenSynthesisMode::kInterpolate, kFormat, kAppUsage, FrameGenMultiplier::k3);
    App app(presenter, runtime);
    app.eye_speed = 0.5;
    for (int i = 0; i < 3; ++i) app.Frame();
    const std::size_t first = runtime.Submissions();
    std::mutex times_mutex;
    std::vector<XrTime> rendered_for;
    const auto start = std::chrono::steady_clock::now();
    // Every other frame renders much faster, as game frames vary: those
    // arrive well before their slot, while the previous real frame's
    // interpolated frames are still being shown.
    const int frames = RunPipelined(
        app, 1500ms, 20ms, 30ms,
        [&](int, const XrFrameState& state) {
            std::scoped_lock lock(times_mutex);
            rendered_for.push_back(state.predictedDisplayTime);
        },
        nullptr, 26ms);
    const double elapsed = Seconds(std::chrono::steady_clock::now() - start);
    const double refresh = 1e9 / static_cast<double>(kPeriod);
    const FrameGenStatus status = presenter.Status();
    Check(status.threaded && status.state == FrameGenState::kActive && !status.full_rate,
          "threaded interpolation: engages on the presenter thread");
    Check(frames / elapsed > refresh / 3 * 0.8,
          "threaded interpolation: the app holds a third of the refresh (" + std::to_string(frames / elapsed) + " fps)");
    const auto log = runtime.Snapshot();
    Check(static_cast<double>(log.size() - first) / elapsed > refresh * 0.85,
          "threaded interpolation: every refresh gets a frame");
    CheckOrderedTimes(log, "threaded interpolation");
    Check(gpu.tuning.mode == FrameGenSynthesisMode::kInterpolate && gpu.tuning.generated == 3 &&
              gpu.tuning.fractions[0] > 0.2f && gpu.tuning.fractions[0] < 0.5f && gpu.tuning.fractions[1] > 0.5f &&
              gpu.tuning.fractions[1] < 0.8f && gpu.tuning.fractions[2] == 1.0f,
          "threaded interpolation: frames a third and two thirds of the way between real frames, then the real "
          "frame's own copy (" +
              std::to_string(gpu.tuning.fractions[0]) + ", " + std::to_string(gpu.tuning.fractions[1]) + ", " +
              std::to_string(gpu.tuning.fractions[2]) + ")");
    // Each real frame's slot, the display time it was rendered for, shows
    // its copy (the last output set; the game may have released its next
    // image by then) right after the frames interpolated toward it.
    const XrSwapchain copy_swapchain = gpu.last[0].outputs.back().swapchain;
    std::size_t real = 0, as_copy = 0, after_two = 0;
    for (std::size_t i = first + 12; i < log.size(); ++i) {
        {
            std::scoped_lock lock(times_mutex);
            if (std::find(rendered_for.begin(), rendered_for.end(), log[i].time) == rendered_for.end()) continue;
        }
        ++real;
        as_copy += log[i].swapchains.size() && log[i].swapchains[0] == copy_swapchain ? 1 : 0;
        auto interpolated = [&](std::size_t j) {
            return !IsAppImage(log[j].swapchains) && log[j].swapchains.size() && log[j].swapchains[0] != copy_swapchain;
        };
        after_two += interpolated(i - 1) && interpolated(i - 2) ? 1 : 0;
    }
    Check(real > 10 && as_copy * 10 >= real * 7 && after_two * 10 >= real * 7,
          "threaded interpolation: real frames' slots show their copies after their interpolated frames (" +
              std::to_string(as_copy) + " and " + std::to_string(after_two) + " of " + std::to_string(real) + ")");
    // No slot shows an image generated for another frame than its views.
    Check(runtime.mismatched_images == 0,
          "threaded interpolation: every output image shown is the one generated with its views (" +
              std::to_string(runtime.mismatched_images.load()) + " mismatched)");
    // The eyes moved +x: interpolated frames sit back toward the previous
    // real frame, a real frame interval (three periods) per unit.
    const float per_unit = static_cast<float>(0.5 * 3.0 * kPeriod * 1e-9);
    Check(std::abs(gpu.last[0].request.shift[0] + per_unit) < 0.05f * per_unit,
          "threaded interpolation: generated frames sit back where the eyes were (" +
              std::to_string(gpu.last[0].request.shift[0]) + " vs " + std::to_string(-per_unit) + ")");
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation,
          "threaded interpolation: runtime and image calls stayed ordered");
}

void TestThreadedToggleAndReset() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    StartThreaded(presenter, gpu, FrameGenMultiplier::k2);
    App app(presenter, runtime);
    for (int i = 0; i < 3; ++i) app.Frame();
    bool saw_threaded = false, saw_passthrough = false, saw_rethreaded = false;
    std::chrono::steady_clock::duration gap{};
    RunPipelined(app, 2000ms, 8ms, 10ms, [&](int frame, const XrFrameState& state) {
        if (frame == 20) {
            saw_threaded = presenter.Status().threaded && state.predictedDisplayPeriod == 2 * kPeriod;
            presenter.Toggle(); // off: the presenter thread hands back while frames are in flight
        } else if (frame == 40) {
            saw_passthrough = !presenter.Status().threaded && state.predictedDisplayPeriod == kPeriod;
            presenter.Toggle(); // on again
        } else if (frame == 70) {
            saw_rethreaded = presenter.Status().threaded;
        }
    }, &gap);
    Check(gap < 200ms, "toggle: leaving and re-entering threaded presentation mid-pipeline never stalls (" +
                           std::to_string(std::chrono::duration<double, std::milli>(gap).count()) + " ms)");
    Check(saw_threaded, "toggle: threaded before the toggle");
    Check(saw_passthrough, "toggle: frames pass straight through after toggling off");
    Check(saw_rethreaded, "toggle: toggling on presents from the thread again");
    CheckOrderedTimes(runtime.Snapshot(), "toggle");

    // A session state change stops the thread between frames.
    presenter.ResetFrames();
    Check(!presenter.Status().threaded, "reset: the presenter thread stops");
    for (int i = 0; i < 8; ++i) app.Frame();
    Check(presenter.Status().threaded, "reset: re-engages after the session settles");
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, "toggle: runtime and image calls stayed ordered");
}

void TestThreadedPipelinedDouble() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    StartThreaded(presenter, gpu, FrameGenMultiplier::k2);
    App app(presenter, runtime);
    // Rendering takes 90% of a 2x frame. Holding early frames must not
    // inflate the predicted lead until the app falls behind.
    const auto start = std::chrono::steady_clock::now();
    const int frames = RunPipelined(app, 2500ms, 16ms, 20ms);
    const double elapsed = Seconds(std::chrono::steady_clock::now() - start);
    const double target = 1e9 / static_cast<double>(kPeriod) / 2;
    Check(frames / elapsed > target * 0.82,
          "2x pipelined: the app holds half the refresh (" + std::to_string(frames / elapsed) + " fps)");
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, "2x pipelined: calls stayed ordered");
}

void TestThreadedDestroyedSwapchain() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    StartThreaded(presenter, gpu, FrameGenMultiplier::k4);
    App app(presenter, runtime);
    app.layers.push_back(reinterpret_cast<const XrCompositionLayerBaseHeader*>(&app.quad));
    for (int i = 0; i < 8; ++i) app.Frame();
    Check(presenter.Status().threaded, "destroy: presenting from its own thread");
    // The app destroys its quad swapchain between frames, as the layer's
    // destroy hook does: forget, then destroy.
    app.layers.pop_back();
    presenter.ForgetSwapchain(app.quad.subImage.swapchain);
    {
        std::scoped_lock lock(g_xr_mutex);
        runtime.destroyed.push_back(app.quad.subImage.swapchain);
    }
    std::this_thread::sleep_for(60ms); // the presenter thread fills slots from the older frame meanwhile
    for (int i = 0; i < 8; ++i) app.Frame();
    Check(!runtime.used_destroyed, "destroy: a destroyed swapchain is never submitted again");
    presenter.Stop();
    Check(!runtime.ordering_violation, "destroy: calls stayed ordered");
}

// Until the presenter thread has stopped (a thread left behind ends on its
// own once its call returns), at most `limit`.
bool PresenterStops(FrameGenPresenter& presenter, std::chrono::milliseconds limit) {
    const auto until = std::chrono::steady_clock::now() + limit;
    while (presenter.PresenterActivity().rfind("presenter thread stopped", 0) != 0) {
        if (std::chrono::steady_clock::now() > until) return false;
        std::this_thread::sleep_for(2ms);
    }
    std::this_thread::sleep_for(50ms); // its last steps after it says so
    return true;
}

// DCS, quitting with Frame Generation presenting from its own thread
// (2026-10-09): the game hung in its teardown. A runtime holding the
// presenter thread inside xrEndFrame (which holds submit_mutex_) never holds
// the game's teardown past the teardown wait: a swapchain destroyed meanwhile
// is forgotten and kept (the later ones only try briefly), ending the session
// leaves the thread stopping, and stopping leaves it behind with what it
// uses (logged with the call it is in). Once the runtime lets it go it ends
// on its own; Frame Generation stays off for the rest of the process.
void TestTeardownPresenterHeldInSubmit() {
    const std::filesystem::path directory =
        std::filesystem::temp_directory_path() / ("vectorxr-presenter-teardown-" + std::to_string(GetCurrentProcessId()));
    std::error_code ignored;
    std::filesystem::remove_all(directory, ignored);
    auto logger = std::make_unique<Logger>();
    logger->Initialize(directory / "teardown.log");
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    gpu.threaded = true;
    gpu.jit = g_jit;
    FrameGenResolvedSettings settings;
    settings.enabled = true;
    settings.synthesis_mode = FrameGenSynthesisMode::kExtrapolate;
    settings.multiplier = FrameGenMultiplier::k2;
    presenter.Configure(settings);
    presenter.SetEngagementPolicy(3, 0ms);
    presenter.SetTeardownWait(300ms);
    presenter.Start(kSession, nullptr, Dispatch(), logger.get(), nullptr,
                    [&](const void*, std::string&) { return std::make_unique<FakeGpu>(&gpu); });
    presenter.TrackSwapchain(kLeft, kFormat, 1, kAppUsage);
    presenter.TrackSwapchain(kRight, kFormat, 1, kAppUsage);
    {
        std::scoped_lock lock(g_xr_mutex);
        g_destroyed.clear();
        g_release_violation = false;
    }
    App app(presenter, runtime);
    for (int i = 0; i < 12; ++i) app.Frame();
    Check(presenter.Status().threaded, "held submit: presenting from its own thread");
    runtime.HoldSubmits();
    Check(runtime.WaitHeld(2000ms), "held submit: the runtime holds the presenter thread in xrEndFrame");
    const std::string activity = presenter.PresenterActivity();
    Check(activity.find("in the runtime's xrEndFrame for") != std::string::npos,
          "held submit: what the presenter thread is in is told (" + activity + ")");

    auto start = std::chrono::steady_clock::now();
    Check(!presenter.ForgetSwapchain(kLeft), "held submit: a swapchain destroyed meanwhile is kept");
    const auto first = std::chrono::steady_clock::now() - start;
    Check(first >= 250ms && first < 1000ms,
          "held submit: the destroy waits the teardown wait, no more (" + std::to_string(Seconds(first)) + " s)");
    start = std::chrono::steady_clock::now();
    Check(!presenter.ForgetSwapchain(kRight), "held submit: the next swapchain is kept too");
    Check(std::chrono::steady_clock::now() - start < 200ms, "held submit: later destroys only try briefly");
    start = std::chrono::steady_clock::now();
    Check(!presenter.ForgetSpace(kSpace), "held submit: a space destroyed meanwhile is kept");
    Check(std::chrono::steady_clock::now() - start < 200ms, "held submit: so does the space's");
    start = std::chrono::steady_clock::now();
    Check(!presenter.ResetFrames(), "held submit: ending the session leaves the thread stopping");
    Check(std::chrono::steady_clock::now() - start < 1000ms, "held submit: ending the session waits no more");
    start = std::chrono::steady_clock::now();
    presenter.Stop();
    Check(std::chrono::steady_clock::now() - start < 1000ms, "held submit: stopping waits no more");
    Check(presenter.PresenterAbandoned() && !presenter.Started(), "held submit: the thread is left behind");

    // The runtime lets it go: it ends on its own.
    runtime.ReleaseHolds();
    Check(PresenterStops(presenter, 2000ms), "held submit: the thread left behind ends once its call returns (" +
                                                 presenter.PresenterActivity() + ")");
    // Frame Generation stays off for the process.
    presenter.Start(kSession, nullptr, Dispatch(), logger.get(), nullptr,
                    [&](const void*, std::string&) { return std::make_unique<FakeGpu>(&gpu); });
    const FrameGenStatus after = presenter.Status();
    Check(after.state == FrameGenState::kUnavailable && !presenter.OwnsPacing(),
          "held submit: Frame Generation stays off for the process (" + after.reason + ")");
    const std::filesystem::path path = logger->ActiveLogPath();
    logger.reset(); // flushed
    std::ifstream file(path);
    const std::string log((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    for (const char* line : {"a swapchain being destroyed waited 300 ms for its presenter thread (presenter thread",
                             "its presenter thread has not stopped after",
                             "Frame Generation leaves its presenter thread behind: it never left the runtime",
                             "in the runtime's xrEndFrame for",
                             "Frame Generation stays off for this process"}) {
        Check(log.find(line) != std::string::npos, std::string("held submit: the log tells \"") + line + "\"");
    }
    file.close();
    std::filesystem::remove_all(directory, ignored);
}

// A runtime holding the presenter thread inside xrWaitFrame until its
// session ends (a runtime may hold its waits while the session stops): a
// stop gives up within the teardown wait; once the session ends (the held
// wait fails) the thread stops, nothing is left behind, and the next
// session presents again.
// A session whose teardown found GPU work unfinished keeps its swapchains,
// for the runtime to free with the session. The next session, here one
// without Frame Generation (never Started), owes that work nothing: its
// swapchains are destroyed downstream as usual.
void TestStalledTeardownDoesNotKeepLaterSwapchains() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    StartPresenter(presenter, gpu, FrameGenSynthesisMode::kExtrapolate);
    gpu.idle_fails = true;
    presenter.Stop();
    Check(!presenter.ForgetSwapchain(kLeft), "stalled teardown: the session's own swapchain is kept");
    gpu.idle_fails = false;
    presenter.BeginSession();
    Check(presenter.ForgetSwapchain(kRight), "stalled teardown: a later session's swapchain is destroyed");
    Check(presenter.ForgetSwapchain(reinterpret_cast<XrSwapchain>(0x77)),
          "stalled teardown: an untracked later swapchain is destroyed");
}

void TestTeardownPresenterReleasedBySessionEnd() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    StartThreaded(presenter, gpu, FrameGenMultiplier::k2);
    presenter.SetTeardownWait(300ms);
    App app(presenter, runtime);
    for (int i = 0; i < 12; ++i) app.Frame();
    Check(presenter.Status().threaded, "held wait: presenting from its own thread");
    runtime.HoldWaits();
    Check(runtime.WaitHeld(2000ms), "held wait: the runtime holds the presenter thread in xrWaitFrame");
    Check(presenter.PresenterActivity().find("in the runtime's xrWaitFrame for") != std::string::npos,
          "held wait: what the presenter thread is in is told (" + presenter.PresenterActivity() + ")");
    // Destroying a swapchain does not wait for a thread holding nothing it needs.
    auto start = std::chrono::steady_clock::now();
    Check(presenter.ForgetSwapchain(kLeft), "held wait: a swapchain destroyed meanwhile goes");
    Check(std::chrono::steady_clock::now() - start < 200ms, "held wait: at once");
    start = std::chrono::steady_clock::now();
    Check(!presenter.StopPresenter(), "held wait: the stop gives up while the runtime holds the thread");
    const auto waited = std::chrono::steady_clock::now() - start;
    Check(waited >= 250ms && waited < 1000ms,
          "held wait: after the teardown wait (" + std::to_string(Seconds(waited)) + " s)");
    runtime.ReleaseHolds(); // the session ended
    start = std::chrono::steady_clock::now();
    Check(presenter.StopPresenter() && !presenter.PresenterAbandoned(),
          "held wait: the thread stops once the runtime lets its wait go");
    Check(std::chrono::steady_clock::now() - start < 300ms, "held wait: at once");
    start = std::chrono::steady_clock::now();
    presenter.Stop();
    Check(std::chrono::steady_clock::now() - start < 500ms && !presenter.PresenterAbandoned(),
          "held wait: the session stops normally");
    // The next session presents from its own thread again.
    Runtime next;
    next.paced = true;
    StartThreaded(presenter, gpu, FrameGenMultiplier::k2);
    App again(presenter, next);
    for (int i = 0; i < 12; ++i) again.Frame();
    Check(presenter.Status().threaded, "held wait: the next session presents from its own thread");
    presenter.Stop();
    Check(!next.ordering_violation && !g_release_violation, "held wait: runtime calls stayed ordered");
}

void TestThreadedRuntimeFailureRecovers() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    StartThreaded(presenter, gpu, FrameGenMultiplier::k2);
    presenter.SetRetryPolicy(0ms, 0);
    App app(presenter, runtime);
    for (int i = 0; i < 8; ++i) app.Frame();
    Check(presenter.Status().threaded, "failure: presenting from its own thread");
    runtime.fail_next_wait = true;
    const auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < 12; ++i) app.Frame();
    Check(std::chrono::steady_clock::now() - start < 600ms, "failure: frames keep flowing after the thread stops");
    const FrameGenStatus status = presenter.Status();
    Check(!status.threaded && status.state == FrameGenState::kPaused, "failure: a runtime error pauses and stops the thread");
    presenter.ResetFrames();
    const auto again = std::chrono::steady_clock::now();
    for (int i = 0; i < 6; ++i) app.Frame();
    Check(std::chrono::steady_clock::now() - again < 400ms, "failure: no frame left in flight holds later waits");
    Check(!runtime.ordering_violation && !g_release_violation, "failure: calls stayed ordered");
}

void TestThreadedMsfsTiming() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    StartThreaded(presenter, gpu, FrameGenMultiplier::k3);
    App app(presenter, runtime);
    app.end_offset_periods = 1;
    const auto start = std::chrono::steady_clock::now();
    std::chrono::steady_clock::duration gap{};
    const int frames = RunPipelined(app, 2500ms, 20ms, 22ms, {}, &gap);
    const double elapsed = Seconds(std::chrono::steady_clock::now() - start);
    const double target = 1e9 / static_cast<double>(kPeriod) / 3;
    Check(presenter.Status().threaded, "msfs timing: presents from its own thread");
    Check(frames / elapsed > target * 0.8,
          "msfs timing: the app holds a third of the refresh (" + std::to_string(frames / elapsed) + " fps)");
    Check(gap < 200ms, "msfs timing: no stalls");
    // Frames are told a period earlier, so their content is rendered for when
    // they are shown and the frames generated after them move forward.
    Check(gpu.tuning.fractions[0] > 0.15f,
          "msfs timing: extrapolation is not clamped away (" + std::to_string(gpu.tuning.fractions[0]) + ")");
    CheckOrderedTimes(runtime.Snapshot(), "msfs timing");
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, "msfs timing: calls stayed ordered");
}

// OpenXR Toolkit's prediction dampening above VectorXR: the game is handed
// now + d * (time - now) and ends its frames for that, which OpenXR Toolkit
// never restores (its layer.cpp xrWaitFrame/xrEndFrame), so frames end for an
// earlier time than VectorXR gave (here a period of the game's earlier). That is not a game convention to compensate (as MSFS's
// period later is): engaged frames keep being told their slot's time. The
// game is told the same times as one ending at the time it was given, while
// MSFS's frames (a period later) are still told a period earlier.
void TestDampenedEndsAreNotCompensated() {
    const auto told_lead = [](int end_offset_periods) {
        FrameGenPresenter presenter;
        GpuLog gpu;
        Runtime runtime;
        runtime.paced = true;
        StartThreaded(presenter, gpu, FrameGenMultiplier::k2);
        App app(presenter, runtime);
        app.end_offset_periods = end_offset_periods;
        RunPipelined(app, 600ms, 8ms, 10ms);
        Check(presenter.Status().threaded, "dampened ends: presents from its own thread");
        std::vector<XrDuration> leads;
        RunPipelined(app, 1200ms, 8ms, 10ms, [&](int, const XrFrameState& state) {
            std::scoped_lock lock(g_xr_mutex);
            if (!runtime.submitted_times.empty()) leads.push_back(state.predictedDisplayTime - runtime.submitted_times.back());
        });
        presenter.Stop();
        Check(!runtime.ordering_violation && !g_release_violation, "dampened ends: calls stayed ordered");
        std::sort(leads.begin(), leads.end());
        Check(!leads.empty(), "dampened ends: frames ended");
        return leads[leads.size() / 2];
    };
    const XrDuration as_given = told_lead(0);
    const XrDuration dampened = told_lead(-1);
    const XrDuration msfs = told_lead(1);
    const auto periods = [](XrDuration duration) { return std::to_string(static_cast<double>(duration) / kPeriod); };
    Check(std::abs(dampened - as_given) < kPeriod / 2,
          "dampened ends: frames ending earlier than given are told the same times (" + periods(dampened) + " against " +
              periods(as_given) + " periods ahead)");
    // At 2x the game's period is two refreshes.
    Check(std::abs(as_given - msfs - 2 * kPeriod) < kPeriod / 2,
          "dampened ends: frames ending a period later are still told a period earlier (" + periods(msfs) +
              " against " + periods(as_given) + " periods ahead)");
}

void TestThreadedPauseRetryMsfsTiming() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    StartThreaded(presenter, gpu, FrameGenMultiplier::k2);
    presenter.SetRetryPolicy(0ms, 3);
    App app(presenter, runtime);
    app.end_offset_periods = 1;
    // The runtime rejects one frame mid-run (as Pimax did after a recenter):
    // the session pauses, retries and presents from the thread again, with
    // frames in flight across each switch.
    bool rethreaded = false;
    std::chrono::steady_clock::duration gap{};
    RunPipelined(app, 3000ms, 8ms, 10ms, [&](int frame, const XrFrameState&) {
        if (frame == 30) runtime.fail_next_submit = true;
        if (frame > 120) rethreaded = rethreaded || presenter.Status().threaded;
    }, &gap);
    Check(gap < 300ms, "pause and retry: no stalls (" +
                           std::to_string(std::chrono::duration<double, std::milli>(gap).count()) + " ms)");
    Check(rethreaded, "pause and retry: presents from its own thread again after the retry");
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, "pause and retry: calls stayed ordered");
}

void TestThreadedDestroyedSpace() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    StartThreaded(presenter, gpu, FrameGenMultiplier::k4);
    App app(presenter, runtime);
    for (int i = 0; i < 8; ++i) app.Frame();
    Check(presenter.Status().threaded, "space: presenting from its own thread");
    // A recenter: the app makes a new reference space and destroys the old.
    const XrSpace old_space = app.projection.space;
    app.projection.space = reinterpret_cast<XrSpace>(0x7);
    presenter.ForgetSpace(old_space);
    {
        std::scoped_lock lock(g_xr_mutex);
        runtime.destroyed_spaces.push_back(old_space);
    }
    std::this_thread::sleep_for(60ms); // the presenter thread fills slots meanwhile
    const auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < 8; ++i) app.Frame();
    Check(std::chrono::steady_clock::now() - start < 600ms, "space: frames keep flowing");
    Check(!runtime.used_destroyed_space, "space: a destroyed space is never submitted again");
    presenter.Stop();
    Check(!runtime.ordering_violation, "space: calls stayed ordered");
}

void TestThreadedKeepsOtherLayers() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    StartThreaded(presenter, gpu, FrameGenMultiplier::k3);
    App app(presenter, runtime);
    app.layers.push_back(reinterpret_cast<const XrCompositionLayerBaseHeader*>(&app.quad));
    for (int i = 0; i < 3; ++i) app.Frame();
    const std::size_t first = runtime.Submissions();
    for (int i = 0; i < 20; ++i) app.Frame();
    presenter.Stop();
    const auto log = runtime.Snapshot();
    bool all = true, any_generated = false, real_depth = true, generated_without_depth = false;
    {
        std::scoped_lock lock(g_xr_mutex);
        for (std::size_t i = first; i < log.size(); ++i) {
            all = all && log[i].layers == 2;
            const bool generated = !IsAppImage(log[i].swapchains);
            any_generated = any_generated || generated;
            if (generated) {
                generated_without_depth = generated_without_depth || !runtime.submitted_depth[i];
            } else {
                real_depth = real_depth && runtime.submitted_depth[i];
            }
        }
    }
    Check(any_generated && all, "threaded: generated frames keep the app's quad layer");
    Check(real_depth, "threaded: real frames keep their depth");
    // Its depth describes the real frame's image and eye position, not a
    // generated frame's moved content seen from where the eye will be.
    Check(generated_without_depth, "threaded: generated frames do not carry the real frame's depth");
    Check(!runtime.ordering_violation, "layers: runtime calls stayed ordered");
}

void TestThreadedUnsupportedLayerPresentsInline() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    StartThreaded(presenter, gpu, FrameGenMultiplier::k2);
    App app(presenter, runtime);
    app.layers.push_back(&app.unknown);
    for (int i = 0; i < 6; ++i) app.Frame();
    const FrameGenStatus status = presenter.Status();
    Check(!status.threaded && status.state == FrameGenState::kActive,
          "unsupported layer: generation runs inline instead of from the thread");
    Check(!runtime.ordering_violation, "unsupported layer: runtime calls stayed ordered");
}

// --- just-in-time synthesis ----------------------------------------------------------

const XrSwapchain kDepthChain = reinterpret_cast<XrSwapchain>(0x21);

// Frames written one at a time on the presenter thread, with the game's
// depth (generated frames are then seen from where the eye is at their time).
void StartJit(FrameGenPresenter& presenter, GpuLog& gpu, FrameGenSynthesisMode mode, FrameGenMultiplier multiplier,
              App*& app_out, Runtime& runtime, std::unique_ptr<App>& app, Logger* logger = nullptr) {
    gpu.threaded = true;
    gpu.jit = true;
    gpu.depth = true;
    StartPresenter(presenter, gpu, mode, kFormat, kAppUsage, multiplier, logger);
    presenter.TrackSwapchain(kDepthChain, 20, 1,
                             XR_SWAPCHAIN_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT);
    app = std::make_unique<App>(presenter, runtime);
    app->depth.subImage.swapchain = kDepthChain;
    app->depth.subImage.imageRect = {{0, 0}, {1600, 1600}};
    app->depth.nearZ = 0.1f;
    app->depth.farZ = 1000.0f;
    app_out = app.get();
}

// The eyes move at `speed` m/s and every frame is rendered from where they
// are at its display time: a refresh showing the content of its own display
// time has its first view there. Returns the share of refreshes after
// `first` (the first `skip` left out) that do, up to a constant offset (an
// app ending frames later than told): frozen or jumping content does not.
double TimelineShare(Runtime& runtime, std::size_t first, std::size_t skip, double speed, double* worst = nullptr) {
    std::vector<double> residuals;
    {
        std::scoped_lock lock(g_xr_mutex);
        for (std::size_t i = first + skip; i < runtime.submitted_times.size(); ++i) {
            if (runtime.submitted_swapchains[i].empty()) continue;
            const double expected = speed * static_cast<double>(runtime.submitted_times[i] - 1'000'000'000) * 1e-9;
            residuals.push_back(runtime.submitted_left_x[i] - expected);
        }
    }
    if (residuals.empty()) return 0.0;
    std::vector<double> sorted = residuals;
    std::sort(sorted.begin(), sorted.end());
    const double median = sorted[sorted.size() / 2];
    const double tolerance = 0.6 * speed * static_cast<double>(kPeriod) * 1e-9;
    std::size_t good = 0;
    double largest = 0.0;
    for (const double residual : residuals) {
        good += std::abs(residual - median) <= tolerance ? 1 : 0;
        largest = std::max(largest, std::abs(residual - median));
    }
    if (worst) *worst = largest / (speed * static_cast<double>(kPeriod) * 1e-9);
    return static_cast<double>(good) / static_cast<double>(residuals.size());
}

int SynthesesWhere(GpuLog& gpu, const std::function<bool(FrameGenSynthesisMode, float)>& match) {
    std::scoped_lock lock(gpu.syntheses_mutex);
    return static_cast<int>(std::count_if(gpu.syntheses.begin(), gpu.syntheses.end(),
                                          [&](const GpuLog::Synthesis& entry) { return match(entry.mode, entry.fraction); }));
}

// Extrapolate just in time while each real frame's game frame is still on
// the GPU at its own refresh (it finishes a refresh and a half after the
// frame is analyzed): nothing is written from it meanwhile (written, a frame
// would wait for it on the runtime's queue, holding the refresh); the frame
// before it is moved on instead.
void TestJitWaitsForNoGameFrame() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    gpu.capture_lag = std::chrono::milliseconds(17);
    Runtime runtime;
    runtime.paced = true;
    std::unique_ptr<App> owned;
    App* app = nullptr;
    StartJit(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::k2, app, runtime, owned);
    app->eye_speed = 0.5;
    for (int i = 0; i < 3; ++i) app->Frame();
    const std::size_t first = runtime.Submissions();
    const auto start = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() - start < 1000ms) {
        const XrFrameState state = app->Wait();
        app->Begin();
        std::this_thread::sleep_for(4ms);
        app->Release();
        Check(XR_SUCCEEDED(app->End(state.predictedDisplayTime)), "jit unready: end");
    }
    const double elapsed = Seconds(std::chrono::steady_clock::now() - start);
    const FrameGenStatus status = presenter.Status();
    const auto log = runtime.Snapshot();
    Check(gpu.uncaptured_writes == 0 && gpu.unmeasured_moves == 0,
          "jit unready: nothing written from a real frame still on the GPU (" +
              std::to_string(gpu.uncaptured_writes.load()) + " uncaptured, " +
              std::to_string(gpu.unmeasured_moves.load()) + " unmeasured)");
    const double refresh = 1e9 / static_cast<double>(kPeriod);
    Check(static_cast<double>(log.size() - first) / elapsed > refresh * 0.85, "jit unready: every refresh gets a frame");
    // A real frame still on the GPU at its refresh would leave the frame
    // before it moved on instead: the lead is never shortened past what the
    // game's GPU needs (a frame ending early but captured only just in time
    // has no refresh to spare), so half the refreshes stay real frames'
    // copies at 2x and the rest are moved on.
    Check(status.lead_slots >= 2, "jit unready: the lead covers the game's GPU (" +
                                      std::to_string(status.lead_slots) + " refreshes)");
    // ...unless, with a lead of four refreshes, the backend's history no
    // longer holds what moving them needs: those are shown unmoved.
    const int moved = SynthesesWhere(gpu, [](FrameGenSynthesisMode mode, float fraction) {
        return mode == FrameGenSynthesisMode::kExtrapolate && fraction > 0.0f;
    });
    Check(moved + static_cast<int>(status.ring_exhausted) > static_cast<int>(refresh * elapsed * 0.4) &&
              gpu.ring_refusals == 0,
          "jit unready: the frames between real frames are moved on (" + std::to_string(moved) + " of " +
              std::to_string(static_cast<int>(refresh * elapsed)) + " refreshes; lead " +
              std::to_string(status.lead_slots) + ", " + std::to_string(status.ring_exhausted) + " ring exhausted, " +
              std::to_string(status.unmeasured_copies) + " unmeasured, " + std::to_string(status.unready_capture) +
              " uncaptured)");
    // Refreshes show new frames, but for those the backend's history no
    // longer allowed to move.
    const double exhausted = static_cast<double>(status.ring_exhausted) / elapsed;
    Check(status.distinct_fps + exhausted > 0.8 * status.output_fps,
          "jit unready: refreshes show new frames (" + std::to_string(status.distinct_fps) + " of " +
              std::to_string(status.output_fps) + " fps, " + std::to_string(exhausted) + "/s ring exhausted)");
    Check(!runtime.ordering_violation && !g_release_violation, "jit unready: calls stayed ordered");
    presenter.Stop();
}

// Between the first threaded wait and the game's first threaded end the
// presenter repeats the last passthrough frame. Its color is still current
// while the game has released just the new depth image.
void TestJitDropsReplacedDepthAtStartup() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    std::unique_ptr<App> owned;
    App* app = nullptr;
    StartJit(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::k2, app, runtime, owned);
    for (int i = 0; i < 3; ++i) app->Frame();
    const XrFrameState state = app->Wait();
    app->Begin();
    Check(presenter.Status().threaded, "startup depth: a threaded frame is open");
    // Allow an in-flight submission to finish before inspecting the next.
    const auto repeated_depth = [&] {
        const std::size_t target = runtime.Submissions() + 2;
        const auto deadline = std::chrono::steady_clock::now() + 1s;
        while (runtime.Submissions() < target && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(1ms);
        }
        std::scoped_lock lock(g_xr_mutex);
        Check(runtime.submitted_depth.size() >= target && IsAppImage(runtime.submitted_swapchains.back()),
              "startup depth: the presenter repeats the game's colors while it renders");
        return static_cast<bool>(runtime.submitted_depth.back());
    };
    Check(repeated_depth(), "startup depth: the current depth accompanies its colors");
    const auto image = (app->image + 1) % 3;
    presenter.NoteRelease(kDepthChain, image);
    presenter.CaptureOnRelease(kDepthChain, image);
    Check(!repeated_depth(), "startup depth: newer depth never accompanies the previous colors");
    for (auto color : {kLeft, kRight}) {
        presenter.NoteRelease(color, image);
        presenter.CaptureOnRelease(color, image);
    }
    Check(XR_SUCCEEDED(app->End(state.predictedDisplayTime)), "startup depth: game end");
    presenter.Stop();
}

// Interpolate and Extrapolate switched while the game runs, just in time,
// with a frame always in flight (the game waits for its next frame before
// ending the last, as MSFS does): the presenter thread restarts in the new
// mode after a short run of steady frames. Engaging frames inline instead
// would keep it from ever starting again (the game held at half rate, inline).
void TestJitModeSwitchRestarts() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    std::unique_ptr<App> owned;
    App* app = nullptr;
    StartJit(presenter, gpu, FrameGenSynthesisMode::kInterpolate, FrameGenMultiplier::kDynamic, app, runtime, owned);
    for (int i = 0; i < 3; ++i) app->Frame();
    FrameGenResolvedSettings settings;
    settings.enabled = true;
    settings.multiplier = FrameGenMultiplier::kDynamic;
    auto extrapolated = [&] {
        return SynthesesWhere(gpu, [](FrameGenSynthesisMode mode, float fraction) {
            return mode == FrameGenSynthesisMode::kExtrapolate && fraction > 0.0f;
        });
    };
    auto between = [&] {
        return SynthesesWhere(gpu, [](FrameGenSynthesisMode mode, float fraction) {
            return mode == FrameGenSynthesisMode::kInterpolate && fraction > 0.0f && fraction < 1.0f;
        });
    };
    auto engaged = [&] {
        const FrameGenStatus status = presenter.Status();
        return status.threaded && status.state == FrameGenState::kActive;
    };
    bool before = false, extrapolating = false, interpolating = false;
    int moved_at_switch = 0, moved_after = 0, between_at_switch = 0, between_after = 0;
    // Dynamic stands by until the game has run below the refresh rate for a
    // while (QuickDynamic); it stays engaged across the mode switches.
    RunPipelined(*app, 900ms, 20ms, 30ms);
    RunPipelined(*app, 4000ms, 20ms, 30ms, [&](int frame, const XrFrameState&) {
        if (frame == 20) {
            before = engaged();
            moved_at_switch = extrapolated();
            settings.synthesis_mode = FrameGenSynthesisMode::kExtrapolate;
            presenter.Configure(settings);
        } else if (frame == 55) {
            extrapolating = engaged();
            moved_after = extrapolated();
            between_at_switch = between();
            settings.synthesis_mode = FrameGenSynthesisMode::kInterpolate;
            presenter.Configure(settings);
        } else if (frame == 90) {
            interpolating = engaged();
            between_after = between();
        }
    });
    Check(before, "mode switch: interpolating from the presenter thread before the switch");
    Check(extrapolating, "mode switch: the presenter thread runs again after switching to Extrapolate");
    Check(moved_after - moved_at_switch > 20, "mode switch: frames are extrapolated after the switch (" +
                                                  std::to_string(moved_after - moved_at_switch) + ")");
    Check(interpolating, "mode switch: the presenter thread runs again after switching back to Interpolate");
    Check(between_after - between_at_switch > 20, "mode switch: frames are interpolated after switching back (" +
                                                      std::to_string(between_after - between_at_switch) + ")");
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, "mode switch: calls stayed ordered");
}

// Turned off while the game's frame wait is under way (where a paced game
// spends most of its time), Frame Generation reads off: the frame that wait
// returns is not engaged, and nothing marks the state active, then waiting.
void TestToggleOffReadsOff() {
    for (const bool jit : {false, true}) {
        const std::string name = jit ? "toggle off (just in time)" : "toggle off (inline)";
        FrameGenPresenter presenter;
        GpuLog gpu;
        Runtime runtime;
        runtime.paced = true;
        std::unique_ptr<App> owned;
        App* app = nullptr;
        if (jit) {
            StartJit(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::kDynamic, app, runtime, owned);
        } else {
            StartPresenter(presenter, gpu, FrameGenSynthesisMode::kExtrapolate);
            owned = std::make_unique<App>(presenter, runtime);
            app = owned.get();
        }
        std::atomic<bool> stop{false};
        // Dynamic engages only for a game well below the refresh rate: it
        // works 20 ms a frame (about 45 fps). Engaged means presenting from
        // the presenter thread there.
        std::thread game([&] {
            while (!stop) {
                const XrFrameState state = app->Wait();
                app->Begin();
                if (jit) SleepPrecise(std::chrono::steady_clock::now() + 20ms);
                app->Release();
                Check(XR_SUCCEEDED(app->End(state.predictedDisplayTime)), name + ": end");
            }
        });
        int engaged = 0, not_off = 0;
        for (int i = 0; i < 8; ++i) {
            // Turned back on, Dynamic stands by and judges the game's rate
            // afresh before it engages again.
            auto active = [&] {
                const FrameGenStatus status = presenter.Status();
                return status.state == FrameGenState::kActive && (!jit || (status.threaded && !status.standby));
            };
            const auto deadline = std::chrono::steady_clock::now() + 3s;
            while (!active() && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(10ms);
            std::this_thread::sleep_for(std::chrono::milliseconds(100 + 7 * i));
            engaged += active() ? 1 : 0;
            Check(!presenter.Toggle(), name + ": turned off");
            std::this_thread::sleep_for(150ms);
            const FrameGenState state = presenter.Status().state;
            if (state != FrameGenState::kOff) {
                ++not_off;
                if (std::getenv("FG_TEST_VERBOSE")) std::cerr << name << ": reads " << ToString(state) << std::endl;
            }
            Check(presenter.Toggle(), name + ": turned on");
        }
        stop = true;
        game.join();
        Check(engaged >= 6, name + ": engaged before each toggle (" + std::to_string(engaged) + " of 8)");
        Check(not_off == 0, name + ": reads off once turned off (" + std::to_string(not_off) + " of 8 did not)");
        presenter.Stop();
        Check(!runtime.ordering_violation && !g_release_violation, name + ": calls stayed ordered");
    }
}

// Just in time, frames moved with the eyes (the game's depth in use) say how
// far in the summary's eyeShiftMm, as frames written together do.
void TestJitEyeShiftReported() {
    const std::filesystem::path directory = std::filesystem::temp_directory_path() /
                                            ("vectorxr-presenter-eyeshift-" + std::to_string(GetCurrentProcessId()));
    std::error_code ignored;
    std::filesystem::remove_all(directory, ignored);
    auto logger = std::make_unique<Logger>();
    logger->Initialize(directory / "eyeshift.log");
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    std::unique_ptr<App> owned;
    App* app = nullptr;
    StartJit(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::k2, app, runtime, owned,
             logger.get());
    presenter.SetSummaryInterval(300ms);
    app->eye_speed = 0.5;
    for (int i = 0; i < 3; ++i) app->Frame();
    const auto start = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() - start < 1200ms) {
        const XrFrameState state = app->Wait();
        app->Begin();
        std::this_thread::sleep_for(4ms);
        app->Release();
        Check(XR_SUCCEEDED(app->End(state.predictedDisplayTime)), "jit eye shift: end");
    }
    presenter.Stop();
    const std::filesystem::path path = logger->ActiveLogPath();
    logger.reset(); // flushed
    std::ifstream file(path);
    double largest = 0.0;
    int summaries = 0;
    const std::string key = "eyeShiftMm=";
    // Each candidate predictor's miss: the eyes move steadily, so the
    // straight-line ones (and the parabola) miss nothing and damped does.
    const std::string predict_key = "eyePredictMissMm=velocity:";
    int predicted = 0;
    double velocity_miss = 1.0, damped_miss = 0.0;
    for (std::string line; std::getline(file, line);) {
        const std::size_t at = line.find(key);
        if (line.find("threaded=1") == std::string::npos || at == std::string::npos) continue;
        ++summaries;
        largest = std::max(largest, std::stod(line.substr(at + key.size())));
        const std::size_t predict_at = line.find(predict_key);
        const std::size_t damped_at = line.find("/damped0.90:");
        if (predict_at != std::string::npos && damped_at != std::string::npos &&
            line.find("/two:") != std::string::npos && line.find("/quadratic:") != std::string::npos &&
            line.find("/twist:") != std::string::npos) {
            ++predicted;
            velocity_miss = std::min(velocity_miss, std::stod(line.substr(predict_at + predict_key.size())));
            damped_miss = std::max(damped_miss, std::stod(line.substr(damped_at + 12)));
        }
    }
    file.close();
    std::filesystem::remove_all(directory, ignored);
    // 0.5 m/s, a frame moved half a 45 fps interval on: about 5.6 mm.
    Check(summaries > 0 && largest > 1.0,
          "jit eye shift: the summaries say how far frames moved with the eyes (" + std::to_string(largest) +
              " mm in " + std::to_string(summaries) + " summaries)");
    Check(predicted > 0 && velocity_miss < 0.01 && damped_miss > velocity_miss,
          "jit eye shift: the summaries measure each eye predictor against the next real frame (velocity " +
              std::to_string(velocity_miss) + " mm, damped " + std::to_string(damped_miss) + " mm in " +
              std::to_string(predicted) + " summaries)");
}

// The eye probe's "key=a/b" summary field, each half none when "-" (or the
// field missing).
std::pair<std::optional<double>, std::optional<double>> EyeProbeField(const std::string& line, const std::string& key) {
    const std::size_t at = line.find(", " + key + "=");
    if (at == std::string::npos) return {};
    const std::string value = line.substr(at + key.size() + 3, line.find(',', at + 2) - (at + key.size() + 3));
    const auto number = [](const std::string& text) -> std::optional<double> {
        if (text.empty() || text[0] == '-') return std::nullopt;
        return std::stod(text);
    };
    const std::size_t slash = value.find('/');
    if (slash == std::string::npos) return {number(value), std::nullopt};
    return {number(value.substr(0, slash)), number(value.substr(slash + 1))};
}

// A count of the summary's "eyeLocate=calls:N/resolved:A+B/..." field (for
// resolved, `between` picks B), 0 when missing.
std::uint64_t EyeProbeCount(const std::string& line, const std::string& name, bool between = false) {
    const std::size_t field = line.find(", eyeLocate=");
    if (field == std::string::npos) return 0;
    const std::size_t end = line.find(',', field + 2);
    const std::size_t at = line.find((name == "calls" ? "=" : "/") + name + ":", field);
    if (at == std::string::npos || at > end) return 0;
    std::size_t start = at + name.size() + 2;
    if (between) start = line.find('+', start) + 1;
    return std::stoull(line.substr(start));
}

// What a just-in-time session with the eye probe on or off did: the probe's
// locates, the summaries, the real frames' display times and those submitted.
struct EyeProbeRun {
    std::vector<LocateCall> calls;
    std::vector<std::string> summaries;
    std::vector<std::string> log;
    std::set<XrTime> real;
    std::set<XrTime> submitted;
    DWORD app_thread{0};
    int frames{0};
    // Each count summed over the summaries.
    std::uint64_t Count(const std::string& name, bool between = false) const {
        std::uint64_t total = 0;
        for (const std::string& line : summaries) total += EyeProbeCount(line, name, between);
        return total;
    }
};

// `begun`: the view configuration the layer says the runtime's session was
// begun on (the presenter is left at its stereo when it is).
EyeProbeRun RunEyeProbe(const std::string& name, FrameGenSynthesisMode mode, bool on,
                        const std::function<void(FakeLocate&)>& answer = {}, std::chrono::milliseconds duration = 900ms,
                        XrViewConfigurationType begun = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO) {
    {
        std::scoped_lock lock(g_locate.mutex);
        g_locate.calls.clear();
        g_locate.configuration = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
        g_locate.speed = 0.5;
        g_locate.offset_y = 0.0f;
        g_locate.flags = XR_VIEW_STATE_ORIENTATION_VALID_BIT | XR_VIEW_STATE_POSITION_VALID_BIT |
                         XR_VIEW_STATE_ORIENTATION_TRACKED_BIT | XR_VIEW_STATE_POSITION_TRACKED_BIT;
        g_locate.frozen = false;
        g_locate.result = XR_SUCCESS;
        g_locate.sleep_us = 0;
        g_locate.check_lock = true;
        g_locate.presenter = nullptr;
        if (answer) answer(g_locate);
    }
    EyeProbeRun run;
    run.app_thread = GetCurrentThreadId();
    HorizonLog log("eyeprobe-" + name);
    {
        FrameGenPresenter presenter;
        GpuLog gpu;
        Runtime runtime;
        runtime.paced = true;
        std::unique_ptr<App> owned;
        App* app = nullptr;
        if (on) _putenv_s("VECTORXR_FRAMEGEN_SYNTH_EYE_PROBE", "1");
        StartJit(presenter, gpu, mode, FrameGenMultiplier::k2, app, runtime, owned, log.logger.get());
        _putenv_s("VECTORXR_FRAMEGEN_SYNTH_EYE_PROBE", "");
        // As the layer at xrBeginSession, after Start.
        if (begun != XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO) presenter.SetRuntimeViewConfiguration(begun);
        {
            std::scoped_lock lock(g_locate.mutex);
            g_locate.presenter = &presenter;
        }
        presenter.SetSummaryInterval(300ms);
        app->eye_speed = 0.5;
        for (int i = 0; i < 3; ++i) run.real.insert(app->Frame().predictedDisplayTime);
        const auto start = std::chrono::steady_clock::now();
        while (std::chrono::steady_clock::now() - start < duration) {
            const XrFrameState state = app->Wait();
            app->Begin();
            std::this_thread::sleep_for(4ms);
            app->Release();
            Check(XR_SUCCEEDED(app->End(state.predictedDisplayTime)), "eye probe " + name + ": end");
            run.real.insert(state.predictedDisplayTime);
            ++run.frames;
        }
        presenter.Stop();
        {
            std::scoped_lock lock(g_locate.mutex);
            g_locate.presenter = nullptr;
            run.calls = g_locate.calls;
        }
        std::scoped_lock lock(g_xr_mutex);
        run.submitted.insert(runtime.submitted_times.begin(), runtime.submitted_times.end());
    }
    {
        const std::filesystem::path path = log.logger->ActiveLogPath();
        run.summaries = log.Summaries(); // closes the log
        std::ifstream file(path);
        for (std::string line; std::getline(file, line);) run.log.push_back(line);
    }
    return run;
}

// Research (VECTORXR_FRAMEGEN_SYNTH_EYE_PROBE=1, log only): each generated
// frame written just in time, the presenter thread asks the runtime where
// the views are at exactly that frame's display time, in the real frame's
// space, holding none of the presenter's locks (its own the fake checks),
// and the summaries score the answer and the eye the frame was shown from
// against the real frames' path. Off, the runtime is never asked. Invalid,
// untracked, repeated, failed and slow answers are counted, never scored;
// enough slow ones stop the probe for the session.
void TestEyeProbe() {
    // Off: not one call, and the summaries as they were.
    const EyeProbeRun off = RunEyeProbe("off", FrameGenSynthesisMode::kExtrapolate, false);
    Check(off.calls.empty(), "eye probe: off, the runtime is never asked (" + std::to_string(off.calls.size()) + ")");
    Check(!off.summaries.empty() && std::none_of(off.summaries.begin(), off.summaries.end(), [](const std::string& line) {
              return line.find("eyeLocate") != std::string::npos;
          }),
          "eye probe: off, the summaries carry none of its fields");

    // The runtime answers 1 mm above the eyes' path, which the real frames
    // follow: the answer misses their path by 1 mm, the eye moved at
    // constant velocity by nothing.
    const auto offset = [](FakeLocate& locate) { locate.offset_y = 0.001f; };
    for (const FrameGenSynthesisMode mode : {FrameGenSynthesisMode::kExtrapolate, FrameGenSynthesisMode::kInterpolate}) {
        const bool extrapolate = mode == FrameGenSynthesisMode::kExtrapolate;
        const std::string name = extrapolate ? "extrapolate" : "interpolate";
        const EyeProbeRun run = RunEyeProbe(name, mode, true, offset);
        Check(static_cast<int>(run.calls.size()) > run.frames / 2,
              "eye probe " + name + ": the runtime is asked for generated frames (" + std::to_string(run.calls.size()) +
                  " calls, " + std::to_string(run.frames) + " real frames)");
        std::size_t at_submitted = 0, at_real = 0, presenter_checked = 0;
        bool ordered = true, own_thread = true, stereo = true, in_space = true, free = true;
        for (std::size_t i = 0; i < run.calls.size(); ++i) {
            const LocateCall& call = run.calls[i];
            at_submitted += run.submitted.count(call.time);
            at_real += run.real.count(call.time);
            ordered = ordered && (i == 0 || call.time > run.calls[i - 1].time);
            own_thread = own_thread && call.thread != run.app_thread && call.thread == run.calls.front().thread;
            stereo = stereo && call.configuration == XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
            in_space = in_space && call.space == kSpace;
            presenter_checked += i < 3 ? 1 : 0;
            free = free && call.presenter_free;
        }
        // (The last frame written may never be submitted: the presenter
        // stopped. A real frame not captured in time has its refresh moved
        // on from the one before.)
        Check(at_submitted + 1 >= run.calls.size() && at_real * 20 <= run.calls.size(),
              "eye probe " + name + ": each call asks for its generated frame's own display time (" +
                  std::to_string(at_submitted) + " of " + std::to_string(run.calls.size()) +
                  " at a submitted time, " + std::to_string(at_real) + " at a real frame's)");
        Check(ordered, "eye probe " + name + ": one call per generated frame, in display-time order");
        Check(own_thread, "eye probe " + name + ": asked from the presenter thread only, never the game's");
        Check(stereo && in_space, "eye probe " + name + ": the stereo views, in the real frame's projection space");
        Check(presenter_checked > 0 && free, "eye probe " + name + ": the presenter's lock is free during the call");
        const std::size_t kind = extrapolate ? 0 : 1;
        // The answer misses by its 1 mm in every summary. The eye shown from
        // is on the path once the game's pace settles (before, a frame past
        // more than one of the previous intervals stays at one: it lags).
        int scored = 0;
        double used_best = 1e9, apart_best = 1e9;
        for (const std::string& line : run.summaries) {
            const auto miss = EyeProbeField(line, extrapolate ? "eyeLocateMissMm" : "eyeLocateBetweenMissMm");
            const auto apart = EyeProbeField(line, "eyeLocateFromUsedMm");
            const auto ms = EyeProbeField(line, "eyeLocateMs");
            if (!miss.first) continue;
            ++scored;
            Check(miss.second && std::abs(*miss.first - 1.0) < 0.01,
                  "eye probe " + name + ": the answer 1 mm off the real path misses it by 1 mm (" + line + ")");
            const std::optional<double> apart_mm = kind == 0 ? apart.first : apart.second;
            Check(apart_mm.has_value(), "eye probe " + name + ": how far the answer is from the eye shown from");
            used_best = std::min(used_best, *miss.second);
            apart_best = std::min(apart_best, std::abs(*apart_mm - 1.0));
            Check(ms.first && ms.second && *ms.first >= 0.0 && *ms.second >= *ms.first,
                  "eye probe " + name + ": the calls' mean and longest time");
        }
        Check(scored > 0 && run.Count("resolved", kind == 1) > 0,
              "eye probe " + name + ": generated frames scored once the real frames either side came (" +
                  std::to_string(scored) + " summaries)");
        Check(used_best < 0.02 && apart_best < 0.02,
              "eye probe " + name + ": settled, the eye shown from is on the path and 1 mm from the answer (" +
                  std::to_string(used_best) + " mm off the path, " + std::to_string(apart_best) + " mm off 1 mm)");
        // (The fake's lock check makes its first calls slow when the game's
        // thread holds the presenter's lock meanwhile: those may be dropped.)
        Check(run.Count("failed") + run.Count("invalid") + run.Count("untracked") + run.Count("same") == 0 &&
                  run.Count("slow") <= presenter_checked,
              "eye probe " + name + ": good answers are all used (failed " + std::to_string(run.Count("failed")) +
                  ", invalid " + std::to_string(run.Count("invalid")) + ", untracked " +
                  std::to_string(run.Count("untracked")) + ", same " + std::to_string(run.Count("same")) + ", slow " +
                  std::to_string(run.Count("slow")) + ")");
    }

    // A runtime session begun on quad views natively (Varjo): the probe asks
    // for that configuration's four views and keeps the first, the left
    // context eye (the fake puts the others 5 mm and more above it).
    {
        constexpr XrViewConfigurationType kQuad = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO_WITH_FOVEATED_INSET;
        const EyeProbeRun run = RunEyeProbe(
            "quad", FrameGenSynthesisMode::kExtrapolate, true,
            [](FakeLocate& locate) {
                locate.offset_y = 0.001f;
                locate.configuration = kQuad;
            },
            900ms, kQuad);
        Check(static_cast<int>(run.calls.size()) > run.frames / 2 &&
                  std::all_of(run.calls.begin(), run.calls.end(),
                              [](const LocateCall& call) { return call.configuration == kQuad && call.capacity >= 4; }),
              "eye probe quad: the session's quad views, with room for their four (" + std::to_string(run.calls.size()) +
                  " calls)");
        int scored = 0;
        for (const std::string& line : run.summaries) {
            const auto miss = EyeProbeField(line, "eyeLocateMissMm");
            if (!miss.first) continue;
            ++scored;
            Check(std::abs(*miss.first - 1.0) < 0.01,
                  "eye probe quad: the first view, 1 mm off the real path, misses it by 1 mm (" + line + ")");
        }
        Check(scored > 0 && run.Count("failed") == 0,
              "eye probe quad: its answers are used (failed " + std::to_string(run.Count("failed")) + ", " +
                  std::to_string(scored) + " summaries scored)");
    }

    // Answers the probe drops, each counted: no valid position, a position
    // not tracked, the same position whatever the time, a failed call (and
    // one for stereo in a runtime session begun on quad views the layer was
    // not told of: the runtime refuses it).
    struct Dropped {
        const char* name;
        const char* count;
        std::function<void(FakeLocate&)> answer;
    };
    const std::vector<Dropped> dropped{
        {"invalid", "invalid", [](FakeLocate& locate) { locate.flags = XR_VIEW_STATE_ORIENTATION_VALID_BIT; }},
        {"untracked", "untracked",
         [](FakeLocate& locate) {
             locate.flags = XR_VIEW_STATE_ORIENTATION_VALID_BIT | XR_VIEW_STATE_POSITION_VALID_BIT |
                            XR_VIEW_STATE_ORIENTATION_TRACKED_BIT;
         }},
        {"same", "same", [](FakeLocate& locate) { locate.frozen = true; }},
        {"failed", "failed", [](FakeLocate& locate) { locate.result = XR_ERROR_RUNTIME_FAILURE; }},
        {"wrongconfig", "failed",
         [](FakeLocate& locate) { locate.configuration = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO_WITH_FOVEATED_INSET; }},
    };
    for (const Dropped& drop : dropped) {
        const EyeProbeRun run = RunEyeProbe(
            drop.name, FrameGenSynthesisMode::kExtrapolate, true,
            [&](FakeLocate& locate) {
                locate.check_lock = false; // no call slow from the check
                drop.answer(locate);
            },
            700ms);
        const std::uint64_t calls = run.Count("calls");
        const std::uint64_t counted = run.Count(drop.count);
        // A frozen runtime's first answer is the one the others repeat.
        const std::uint64_t expected = std::string(drop.name) == "same" && calls ? calls - 1 : calls;
        Check(calls > 3 && counted >= expected && counted <= calls,
              std::string("eye probe: ") + drop.name + " answers are counted (" + std::to_string(counted) + " of " +
                  std::to_string(calls) + ")");
        // Only a frozen runtime's first answer, the one repeated, is scored.
        const bool same = std::string(drop.name) == "same";
        Check(run.Count("resolved") + run.Count("resolved", true) <= (same ? 1u : 0u) &&
                  (same || std::all_of(run.summaries.begin(), run.summaries.end(), [](const std::string& line) {
                       return !EyeProbeField(line, "eyeLocateMissMm").first;
                   })),
              std::string("eye probe: ") + drop.name + " answers are never scored");
    }

    // Slow calls (4 ms each, past 3 ms) are dropped, and eight stop the probe
    // for the session.
    const EyeProbeRun slow = RunEyeProbe("slow", FrameGenSynthesisMode::kExtrapolate, true,
                                         [](FakeLocate& locate) { locate.sleep_us = 4000; }, 700ms);
    Check(slow.calls.size() == 8, "eye probe: eight slow calls stop it (" + std::to_string(slow.calls.size()) + ")");
    Check(slow.Count("slow") == slow.Count("calls") && slow.Count("resolved") == 0,
          "eye probe: slow answers are counted, never scored");
    Check(std::any_of(slow.log.begin(), slow.log.end(),
                      [](const std::string& line) { return line.find("eye probe stops for the session") != std::string::npos; }) &&
              std::any_of(slow.summaries.begin(), slow.summaries.end(),
                          [](const std::string& line) { return line.find("/stopped") != std::string::npos; }),
          "eye probe: stopping is logged, and the summaries say so");
}

// Extrapolate at 3x, each generated frame written right before its refresh:
// one output image per eye whatever the multiplier, the game's own frame in
// its refresh, and every other refresh moved on from it by its time.
void TestJitExtrapolation() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    std::unique_ptr<App> owned;
    App* app = nullptr;
    StartJit(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::k3, app, runtime, owned);
    app->eye_speed = 0.5;
    for (int i = 0; i < 3; ++i) app->Frame();
    const std::size_t first = runtime.Submissions();
    const auto start = std::chrono::steady_clock::now();
    int frames = 0;
    while (std::chrono::steady_clock::now() - start < 1200ms) {
        const XrFrameState state = app->Wait();
        app->Begin();
        std::this_thread::sleep_for(4ms);
        app->Release();
        Check(XR_SUCCEEDED(app->End(state.predictedDisplayTime)), "jit extrapolation: end");
        ++frames;
    }
    const double elapsed = Seconds(std::chrono::steady_clock::now() - start);
    const FrameGenStatus status = presenter.Status();
    Check(status.threaded && status.state == FrameGenState::kActive, "jit extrapolation: presents from its own thread");
    const auto log = runtime.Snapshot();
    // Real frames are shown as exact copies, like the frames moved on from
    // them: the runtime never shows the game's own images.
    std::size_t app_images = 0;
    for (std::size_t i = first + 20; i < log.size(); ++i) app_images += IsAppImage(log[i].swapchains) ? 1 : 0;
    Check(app_images == 0, "jit extrapolation: the game's own images are never shown (" + std::to_string(app_images) + ")");
    const int copies = SynthesesWhere(gpu, [](FrameGenSynthesisMode mode, float fraction) {
        return (mode == FrameGenSynthesisMode::kInterpolate && fraction == 1.0f) ||
               (mode == FrameGenSynthesisMode::kExtrapolate && fraction == 0.0f);
    });
    const int moved = SynthesesWhere(gpu, [](FrameGenSynthesisMode mode, float fraction) {
        return mode == FrameGenSynthesisMode::kExtrapolate && fraction > 0.0f;
    });
    const double share = static_cast<double>(copies) / static_cast<double>(copies + moved);
    Check(share > 0.25 && share < 0.42, "jit extrapolation: one real frame's copy in three refreshes (" +
                                            std::to_string(share) + ")");
    const double refresh = 1e9 / static_cast<double>(kPeriod);
    Check(static_cast<double>(log.size() - first) / elapsed > refresh * 0.85, "jit extrapolation: every refresh gets a frame");
    Check(status.distinct_fps > 0.8 * status.output_fps,
          "jit extrapolation: refreshes show new frames (" + std::to_string(status.distinct_fps) + " of " +
              std::to_string(status.output_fps) + " fps)");
    Check(gpu.analyzes > frames / 2 && gpu.executes == gpu.analyzes,
          "jit extrapolation: each real frame is measured once, nothing generated with it");
    Check(SynthesesWhere(gpu, [](FrameGenSynthesisMode mode, float fraction) {
              return mode == FrameGenSynthesisMode::kExtrapolate && fraction > 0.2f && fraction < 0.9f;
          }) > frames / 2,
          "jit extrapolation: frames written a third and two thirds of an interval past the real frame");
    int creates = 0;
    {
        std::scoped_lock lock(g_xr_mutex);
        creates = g_creates;
    }
    Check(creates == 2, "jit extrapolation: one output swapchain per eye at 3x (" + std::to_string(creates) + ")");
    Check(runtime.mismatched_images == 0, "jit extrapolation: every image shown was written for its views (" +
                                              std::to_string(runtime.mismatched_images.load()) + " mismatched)");
    double worst = 0.0;
    const double timeline = TimelineShare(runtime, first, 20, app->eye_speed, &worst);
    Check(timeline > 0.95, "jit extrapolation: refreshes show their own time (" + std::to_string(timeline) + ", worst " +
                               std::to_string(worst) + " periods)");
    CheckOrderedTimes(log, "jit extrapolation");
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, "jit extrapolation: calls stayed ordered");
}

// Edge fill just in time (Extrapolate at 3x): every frame the presenter
// thread writes, real frames' exact copies too, goes to an output widened
// by the margins, the frame at their corner, and is shown with the field of
// view widened to match, never with the game's depth.
void TestJitEdgeFill() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    gpu.edge_fill = true;
    Runtime runtime;
    runtime.paced = true;
    std::unique_ptr<App> owned;
    App* app = nullptr;
    StartJit(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::k3, app, runtime, owned);
    FrameGenResolvedSettings settings;
    settings.enabled = true;
    settings.synthesis_mode = FrameGenSynthesisMode::kExtrapolate;
    settings.multiplier = FrameGenMultiplier::k3;
    settings.edge_fill = true;
    presenter.Configure(settings);
    for (int i = 0; i < 3; ++i) app->Frame();
    const std::size_t first = runtime.Submissions();
    const auto start = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() - start < 700ms) {
        const XrFrameState state = app->Wait();
        app->Begin();
        std::this_thread::sleep_for(4ms);
        app->Release();
        Check(XR_SUCCEEDED(app->End(state.predictedDisplayTime)), "jit edge fill: end");
    }
    const FrameGenStatus status = presenter.Status();
    Check(status.threaded && status.state == FrameGenState::kActive, "jit edge fill: presents from its own thread");
    const FrameGenEdgeMargins margins = TestAppMargins();
    std::size_t outputs = 0, misplaced = 0;
    {
        std::scoped_lock lock(gpu.syntheses_mutex);
        for (const auto& images : gpu.synthesis_outputs) {
            for (const FrameGenImage& image : images) {
                ++outputs;
                misplaced += image.content.x != static_cast<std::int32_t>(margins.left) ||
                                     image.content.y != static_cast<std::int32_t>(margins.up) ||
                                     image.rect.extent.width != static_cast<std::int32_t>(1600 + margins.left + margins.right)
                                 ? 1
                                 : 0;
            }
        }
    }
    Check(outputs > 20 && misplaced == 0, "jit edge fill: every frame written is placed inside its margins (" +
                                              std::to_string(misplaced) + " of " + std::to_string(outputs) + " not)");
    std::size_t shown = 0, plain = 0;
    {
        std::scoped_lock lock(g_xr_mutex);
        for (std::size_t i = first + 10; i < runtime.submitted_views.size(); ++i) {
            if (runtime.submitted_views[i].empty()) continue;
            ++shown;
            plain += ShowsFilled(runtime.submitted_views[i], margins) && !runtime.submitted_depth[i] ? 0 : 1;
        }
    }
    Check(shown > 20 && plain == 0, "jit edge fill: every refresh is shown widened across the margins (" +
                                        std::to_string(plain) + " of " + std::to_string(shown) + " not)");
    int creates = 0;
    {
        std::scoped_lock lock(g_xr_mutex);
        creates = g_creates;
    }
    Check(creates == 2, "jit edge fill: one output per eye, made once (" + std::to_string(creates) + ")");
    // Frames the backend copied in: shown from their own region, unwidened.
    gpu.edges_filled = false;
    std::size_t copied_from = 0;
    {
        std::scoped_lock lock(g_xr_mutex);
        copied_from = runtime.submitted_views.size();
    }
    const auto copied_start = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() - copied_start < 300ms) {
        const XrFrameState state = app->Wait();
        app->Begin();
        std::this_thread::sleep_for(4ms);
        app->Release();
        Check(XR_SUCCEEDED(app->End(state.predictedDisplayTime)), "jit edge fill: end");
    }
    std::size_t copied_shown = 0, widened = 0;
    {
        std::scoped_lock lock(g_xr_mutex);
        // A few refreshes in: frames written before the switch may still show.
        for (std::size_t i = copied_from + 6; i < runtime.submitted_views.size(); ++i) {
            const auto& views = runtime.submitted_views[i];
            if (views.empty()) continue;
            ++copied_shown;
            const XrRect2Di& rect = views[0].subImage.imageRect;
            widened += rect.offset.x == static_cast<std::int32_t>(margins.left) && rect.extent.width == 1600 &&
                               views[0].fov.angleLeft == -0.8f
                           ? 0
                           : 1;
        }
    }
    Check(copied_shown > 5 && widened == 0, "jit edge fill: frames copied in are shown from their own region (" +
                                                std::to_string(widened) + " of " + std::to_string(copied_shown) + " not)");
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, "jit edge fill: calls stayed ordered");
}

// Interpolate at 3x just in time: the presenter thread shows every refresh,
// each real frame's own refresh its exact copy, the two refreshes before it
// the frames between it and the previous one, and the game keeps its pace.
void TestJitInterpolation() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    std::unique_ptr<App> owned;
    App* app = nullptr;
    StartJit(presenter, gpu, FrameGenSynthesisMode::kInterpolate, FrameGenMultiplier::k3, app, runtime, owned);
    app->eye_speed = 0.5;
    for (int i = 0; i < 3; ++i) app->Frame();
    const std::size_t first = runtime.Submissions();
    const auto start = std::chrono::steady_clock::now();
    std::chrono::steady_clock::duration gap{};
    const int frames = RunPipelined(*app, 1500ms, 20ms, 30ms, {}, &gap, 26ms);
    const double elapsed = Seconds(std::chrono::steady_clock::now() - start);
    const double refresh = 1e9 / static_cast<double>(kPeriod);
    const FrameGenStatus status = presenter.Status();
    Check(status.threaded && status.state == FrameGenState::kActive, "jit interpolation: presents from its own thread");
    Check(frames / elapsed > refresh / 3 * 0.8,
          "jit interpolation: the app holds a third of the refresh (" + std::to_string(frames / elapsed) + " fps)");
    const auto log = runtime.Snapshot();
    Check(static_cast<double>(log.size() - first) / elapsed > refresh * 0.85, "jit interpolation: every refresh gets a frame");
    std::size_t app_images = 0;
    for (std::size_t i = first + 12; i < log.size(); ++i) app_images += IsAppImage(log[i].swapchains) ? 1 : 0;
    Check(app_images == 0, "jit interpolation: refreshes show written frames, not the game's swapchain (" +
                               std::to_string(app_images) + ")");
    const int between = SynthesesWhere(gpu, [](FrameGenSynthesisMode mode, float fraction) {
        return mode == FrameGenSynthesisMode::kInterpolate && fraction > 0.2f && fraction < 0.8f;
    });
    const int copies = SynthesesWhere(gpu, [](FrameGenSynthesisMode mode, float fraction) {
        return mode == FrameGenSynthesisMode::kInterpolate && fraction == 1.0f;
    });
    Check(between > frames && copies > frames / 2 && copies < frames * 3 / 2,
          "jit interpolation: two frames between real frames, then the real frame's copy (" + std::to_string(between) +
              " between, " + std::to_string(copies) + " copies, " + std::to_string(frames) + " real)");
    Check(runtime.mismatched_images == 0, "jit interpolation: every image shown was written for its views (" +
                                              std::to_string(runtime.mismatched_images.load()) + " mismatched)");
    double worst = 0.0;
    const double timeline = TimelineShare(runtime, first, 12, app->eye_speed, &worst);
    Check(timeline > 0.95, "jit interpolation: refreshes show their own time (" + std::to_string(timeline) + ", worst " +
                               std::to_string(worst) + " periods)");
    Check(status.distinct_fps > 0.9 * status.output_fps,
          "jit interpolation: every refresh is a new frame (" + std::to_string(status.distinct_fps) + " of " +
              std::to_string(status.output_fps) + " fps)");
    Check(gap < 200ms, "jit interpolation: no stalls");
    int creates = 0;
    {
        std::scoped_lock lock(g_xr_mutex);
        creates = g_creates;
    }
    Check(creates == 2, "jit interpolation: one output swapchain per eye (" + std::to_string(creates) + ")");
    CheckOrderedTimes(log, "jit interpolation");
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, "jit interpolation: calls stayed ordered");
}

// Dynamic interpolation: an MSFS-like game runs at its own varying rate,
// every refresh shows its own time between the real frames either side, and
// a real frame far later than its pace is covered by frames moved on past
// the newest one instead of a freeze and a jump.
void TestJitDynamicInterpolation() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    std::unique_ptr<App> owned;
    App* app = nullptr;
    StartJit(presenter, gpu, FrameGenSynthesisMode::kInterpolate, FrameGenMultiplier::kDynamic, app, runtime, owned);
    app->eye_speed = 0.5;
    app->end_offset_periods = 1;
    // Standing by until the game has run below the refresh rate a while.
    RunPipelined(*app, 900ms, 16ms, 26ms, {}, nullptr, 8ms);
    Check(presenter.Status().threaded && !presenter.Status().standby, "jit dynamic interpolation: engages");
    const std::size_t first = runtime.Submissions();
    const auto start = std::chrono::steady_clock::now();
    std::chrono::steady_clock::duration gap{};
    int covers_before = 0;
    const int frames = RunPipelined(
        *app, 2000ms, 16ms, 26ms,
        [&](int frame, const XrFrameState&) {
            if (frame == 40) {
                covers_before = SynthesesWhere(gpu, [](FrameGenSynthesisMode mode, float fraction) {
                    return mode == FrameGenSynthesisMode::kExtrapolate && fraction > 0.0f;
                });
                std::this_thread::sleep_for(40ms); // one frame far slower than the rest
            }
        },
        &gap, 8ms);
    const double elapsed = Seconds(std::chrono::steady_clock::now() - start);
    const double refresh = 1e9 / static_cast<double>(kPeriod);
    const FrameGenStatus status = presenter.Status();
    Check(status.threaded && status.dynamic && status.state == FrameGenState::kActive,
          "jit dynamic interpolation: presents from its own thread, dynamically");
    Check(presenter.OsdText().find("Interpolate") != std::string::npos &&
              presenter.OsdText().find("Dynamic") != std::string::npos,
          "jit dynamic interpolation: the OSD says Interpolate and Dynamic (" + presenter.OsdText() + ")");
    Check(frames / elapsed > refresh / 3 * 1.15,
          "jit dynamic interpolation: the app is not held to a third of the refresh (" + std::to_string(frames / elapsed) +
              " fps)");
    const auto log = runtime.Snapshot();
    double longest_ms = 0.0;
    std::size_t longest_at = 0;
    {
        std::scoped_lock lock(g_xr_mutex);
        for (std::size_t i = first + 1; i < runtime.submitted_at.size(); ++i) {
            const double ms = std::chrono::duration<double, std::milli>(runtime.submitted_at[i] - runtime.submitted_at[i - 1]).count();
            if (ms > longest_ms) {
                longest_ms = ms;
                longest_at = i - first;
            }
        }
    }
    if (std::getenv("FG_TEST_GAPS")) {
        std::scoped_lock lock(g_xr_mutex);
        for (std::size_t i = first + 1; i < runtime.submitted_at.size(); ++i) {
            const double ms = std::chrono::duration<double, std::milli>(runtime.submitted_at[i] - runtime.submitted_at[i - 1]).count();
            const double t = std::chrono::duration<double, std::milli>(runtime.submitted_at[i] - start).count();
            if (ms > 16.0) std::cerr << "gap " << ms << " ms at " << t << " ms (submission " << i - first << ", time "
                                     << (runtime.submitted_times[i] - runtime.submitted_times[i - 1]) / 1e6 << " ms)\n";
        }
    }
    Check(static_cast<double>(log.size() - first) / elapsed > refresh * 0.85,
          "jit dynamic interpolation: every refresh gets a frame (" +
              std::to_string(static_cast<double>(log.size() - first) / elapsed) + " fps, longest gap " +
              std::to_string(longest_ms) + " ms at submission " + std::to_string(longest_at) + " of " +
              std::to_string(log.size() - first) + ")");
    double worst = 0.0;
    const double timeline = TimelineShare(runtime, first, 30, app->eye_speed, &worst);
    Check(timeline > 0.95, "jit dynamic interpolation: refreshes show their own time (" + std::to_string(timeline) +
                               ", worst " + std::to_string(worst) + " periods)");
    const int covers = SynthesesWhere(gpu, [](FrameGenSynthesisMode mode, float fraction) {
        return mode == FrameGenSynthesisMode::kExtrapolate && fraction > 0.0f;
    });
    Check(covers > covers_before, "jit dynamic interpolation: the slow frame's refreshes were covered (" +
                                      std::to_string(covers_before) + " then " + std::to_string(covers) + ")");
    Check(status.distinct_fps > 0.9 * status.output_fps,
          "jit dynamic interpolation: refreshes show new frames (" + std::to_string(status.distinct_fps) + " of " +
              std::to_string(status.output_fps) + " fps)");
    Check(runtime.mismatched_images == 0, "jit dynamic interpolation: every image shown was written for its views (" +
                                              std::to_string(runtime.mismatched_images.load()) + " mismatched)");
    Check(gap < 200ms, "jit dynamic interpolation: no stalls");
    CheckOrderedTimes(log, "jit dynamic interpolation");
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, "jit dynamic interpolation: calls stayed ordered");
}

// Repeats the one-interval clamp of extrapolation predicts between real frames shown at `times`: a frame whose
// interval from the one before is p refreshes, followed by the next after g, is moved a whole interval on by its
// p-th refresh, and shows that again in each of the g - 1 - p refreshes left.
std::size_t ClampedRepeats(const std::vector<XrTime>& times) {
    std::size_t repeats = 0;
    for (std::size_t i = 2; i < times.size(); ++i) {
        const XrTime p = (times[i - 1] - times[i - 2] + kPeriod / 2) / kPeriod;
        const XrTime g = (times[i] - times[i - 1] + kPeriod / 2) / kPeriod;
        if (g - 1 > p) repeats += static_cast<std::size_t>(g - 1 - p);
    }
    return repeats;
}

// Refreshes the runtime was given after `from` and before `to`, and how many of them showed the same eye position
// as the refresh before: the same frame again.
std::pair<std::size_t, std::size_t> ShownRepeats(Runtime& runtime, XrTime from, XrTime to) {
    std::scoped_lock lock(g_xr_mutex);
    std::size_t refreshes = 0;
    std::size_t repeats = 0;
    for (std::size_t i = 1; i < runtime.submitted_times.size(); ++i) {
        const XrTime time = runtime.submitted_times[i];
        if (time <= from || time >= to || runtime.submitted_swapchains[i].empty()) continue;
        ++refreshes;
        repeats += runtime.submitted_left_x[i] == runtime.submitted_left_x[i - 1] ? 1 : 0;
    }
    return {refreshes, repeats};
}

// Dynamic extrapolation just in time: the game runs at its own rate and
// every refresh between its frames is written for its own time.
void TestJitDynamicExtrapolation() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    std::unique_ptr<App> owned;
    App* app = nullptr;
    StartJit(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::kDynamic, app, runtime, owned);
    app->eye_speed = 0.5;
    app->end_offset_periods = 1;
    // Standing by until the game has run below the refresh rate a while;
    // engaged, it runs at its own rate.
    RunPipelined(*app, 900ms, 16ms, 26ms, {}, nullptr, 8ms);
    Check(presenter.Status().threaded && !presenter.Status().standby, "jit dynamic extrapolation: engages");
    const std::size_t first = runtime.Submissions();
    const auto start = std::chrono::steady_clock::now();
    std::chrono::steady_clock::duration gap{};
    // Each real frame's display time as the game ends it (one told period late, as MSFS does), and as predicted.
    std::vector<XrTime> ended_times;
    std::vector<XrTime> predicted_times;
    const int frames = RunPipelined(
        *app, 1500ms, 16ms, 26ms,
        [&](int, const XrFrameState& state) {
            ended_times.push_back(state.predictedDisplayTime + state.predictedDisplayPeriod * app->end_offset_periods);
            predicted_times.push_back(state.predictedDisplayTime);
        },
        &gap, 8ms);
    const double elapsed = Seconds(std::chrono::steady_clock::now() - start);
    const double refresh = 1e9 / static_cast<double>(kPeriod);
    const FrameGenStatus status = presenter.Status();
    // Past the first frames (engagement), up to the last.
    const std::vector<XrTime> steady_ended(ended_times.begin() + std::min<std::size_t>(10, ended_times.size()),
                                           ended_times.end());
    const std::vector<XrTime> steady_predicted(
        predicted_times.begin() + std::min<std::size_t>(10, predicted_times.size()), predicted_times.end());
    const auto [window, shown] =
        steady_ended.size() > 2 ? ShownRepeats(runtime, steady_ended[1], steady_ended.back())
                                : std::pair<std::size_t, std::size_t>{0, 0};
    if (std::getenv("FG_TEST_STATS")) {
        std::map<XrTime, int> steps;
        for (std::size_t i = 1; i < steady_ended.size(); ++i) {
            ++steps[(steady_ended[i] - steady_ended[i - 1] + kPeriod / 2) / kPeriod];
        }
        std::cerr << "jit dynamic extrapolation: distinct " << status.distinct_fps << " of " << status.output_fps
                  << " fps, app " << frames / elapsed << " fps; window " << window << " refreshes, shown repeats "
                  << shown << ", clamp predicts " << ClampedRepeats(steady_ended) << " (ended times), "
                  << ClampedRepeats(steady_predicted) << " (predicted times); steps";
        for (const auto& [refreshes, count] : steps) std::cerr << ' ' << refreshes << 'x' << count;
        std::cerr << '\n';
    }
    Check(status.threaded && status.dynamic, "jit dynamic extrapolation: presents dynamically from its own thread");
    Check(frames / elapsed > refresh / 3 * 1.15,
          "jit dynamic extrapolation: the app is not held to a third of the refresh (" + std::to_string(frames / elapsed) +
              " fps)");
    const auto log = runtime.Snapshot();
    Check(static_cast<double>(log.size() - first) / elapsed > refresh * 0.85,
          "jit dynamic extrapolation: every refresh gets a frame");
    // A real frame later than a whole interval of its varying pace holds its motion at one interval (as frames
    // written together do): repeats. How many depends on how the game's frames fall on refreshes. This one
    // alternates 18 and 26 ms frames, which land 2 and 2 refreshes apart in one phase (no repeats) and 1 and 3
    // in another (one refresh in four repeats), so a fixed share of new frames fails in the second phase. The
    // refreshes shown may repeat only where the clamp says, give or take a late frame or two (+2).
    Check(window > 50 && shown <= ClampedRepeats(steady_ended) + 2,
          "jit dynamic extrapolation: refreshes repeat only where a frame is more than an interval late (" +
              std::to_string(shown) + " of " + std::to_string(window) + " repeated, " +
              std::to_string(ClampedRepeats(steady_ended)) + " expected)");
    Check(runtime.mismatched_images == 0, "jit dynamic extrapolation: every image shown was written for its views");
    int creates = 0;
    {
        std::scoped_lock lock(g_xr_mutex);
        creates = g_creates;
    }
    Check(creates == 2, "jit dynamic extrapolation: one output swapchain per eye (" + std::to_string(creates) + ")");
    Check(gap < 200ms, "jit dynamic extrapolation: no stalls");
    CheckOrderedTimes(log, "jit dynamic extrapolation");
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, "jit dynamic extrapolation: calls stayed ordered");
}

void TestDepthCapture() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    gpu.depth = true;
    Runtime runtime;
    StartPresenter(presenter, gpu, FrameGenSynthesisMode::kExtrapolate);
    const XrSwapchain depth_chain = reinterpret_cast<XrSwapchain>(0x21);
    XrSwapchainCreateInfo depth_info{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    depth_info.usageFlags = XR_SWAPCHAIN_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    Check(presenter.SourceUsage(depth_info) == XR_SWAPCHAIN_USAGE_SAMPLED_BIT,
          "depth: depth swapchains get the usage depth capture needs");
    presenter.TrackSwapchain(depth_chain, 20, 1,
                             XR_SWAPCHAIN_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT);
    App app(presenter, runtime);
    app.depth.subImage.swapchain = depth_chain; // both views share one depth chain here
    app.depth.subImage.imageRect = {{0, 0}, {1200, 1200}};
    app.depth.minDepth = 0.0f;
    app.depth.maxDepth = 1.0f;
    app.depth.nearZ = 0.1f;
    app.depth.farZ = 1000.0f;
    for (int i = 0; i < 8; ++i) app.Frame();
    Check(gpu.depth_captures > 0, "depth: released depth images are captured");
    Check(gpu.executes > 0 && gpu.last[0].request.depth && gpu.last[1].request.depth,
          "depth: generation asks for the captured depth");
    Check(gpu.last[0].request.shift == std::array<float, 3>{0.0f, 0.0f, 0.0f},
          "depth: still eyes do not shift generated frames");
    // The fake backend never decides how to read the depth.
    Check(presenter.Status().depth == FrameGenDepthState::kChecking, "depth: reported as being checked");

    // The eyes keep moving: generated frames are asked to follow them as
    // they moved between the real frames, and are submitted from where the
    // eye will be.
    app.eye_speed = 0.5;
    for (int i = 0; i < 6; ++i) app.Frame();
    // 2x extrapolation: one generated frame a period past the newest, half
    // a real frame interval: the eye moves 0.5 m/s * 2 periods per unit.
    const float per_unit = static_cast<float>(0.5 * 2.0 * kPeriod * 1e-9);
    Check(std::abs(gpu.last[0].request.shift[0] - per_unit) < 0.05f * per_unit &&
              std::abs(gpu.last[1].request.shift[0] - per_unit) < 0.05f * per_unit &&
              std::abs(gpu.last[0].request.shift[1]) < 1e-6f,
          "depth: generated frames follow the eyes (" + std::to_string(gpu.last[0].request.shift[0]) + " vs " +
              std::to_string(per_unit) + ")");
    bool shifted_pose = false;
    {
        std::scoped_lock lock(g_xr_mutex);
        for (std::size_t i = 1; i < runtime.submitted_swapchains.size(); ++i) {
            if (!IsAppImage(runtime.submitted_swapchains[i]) && IsAppImage(runtime.submitted_swapchains[i - 1]) &&
                runtime.submitted_left_x[i] > runtime.submitted_left_x[i - 1] + 1e-4f) {
                shifted_pose = true; // ahead of the real frame before it
            }
        }
    }
    Check(shifted_pose, "depth: generated frames are submitted from the moved eye position");
    Check(!runtime.ordering_violation && !g_release_violation, "depth: calls stayed ordered");

    // Without the depth usage the image is never read.
    FrameGenPresenter plain;
    GpuLog plain_gpu;
    plain_gpu.depth = true;
    Runtime plain_runtime;
    StartPresenter(plain, plain_gpu, FrameGenSynthesisMode::kExtrapolate);
    plain.TrackSwapchain(depth_chain, 20, 1, XR_SWAPCHAIN_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT);
    App plain_app(plain, plain_runtime);
    plain_app.depth.subImage.swapchain = depth_chain;
    for (int i = 0; i < 8; ++i) plain_app.Frame();
    Check(plain_gpu.depth_captures == 0 && plain_gpu.executes > 0 && !plain_gpu.last[0].request.depth,
          "depth: a depth image without the sampling usage is left alone");
    Check(plain.Status().depth == FrameGenDepthState::kNotReadable, "depth: unreadable depth is reported");

    // A game that sends no depth.
    FrameGenPresenter none;
    GpuLog none_gpu;
    none_gpu.depth = true;
    Runtime none_runtime;
    StartPresenter(none, none_gpu, FrameGenSynthesisMode::kExtrapolate);
    App none_app(none, none_runtime);
    for (auto& view : none_app.views) view.next = nullptr;
    Check(none.Status().depth == FrameGenDepthState::kUnknown, "depth: nothing reported before generated frames");
    for (int i = 0; i < 8; ++i) none_app.Frame();
    Check(none.Status().depth == FrameGenDepthState::kNotSent, "depth: a game without depth is reported");
}

// Research (VECTORXR_FRAMEGEN_SYNTH_EYE): extrapolating, generated frames'
// eyes go where the chosen predictor puts them (damped: its share of the
// movement); interpolating, they stay on the line between the pair.
void TestEyePredictionSwitch() {
    const auto shift_of = [](FrameGenSynthesisMode mode, const char* eye) {
        _putenv_s("VECTORXR_FRAMEGEN_SYNTH_EYE", eye);
        FrameGenPresenter presenter;
        GpuLog gpu;
        gpu.depth = true;
        Runtime runtime;
        StartPresenter(presenter, gpu, mode);
        _putenv_s("VECTORXR_FRAMEGEN_SYNTH_EYE", "");
        const XrSwapchain depth_chain = reinterpret_cast<XrSwapchain>(0x21);
        presenter.TrackSwapchain(depth_chain, 20, 1,
                                 XR_SWAPCHAIN_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT);
        App app(presenter, runtime);
        app.depth.subImage.swapchain = depth_chain;
        app.depth.subImage.imageRect = {{0, 0}, {1200, 1200}};
        app.depth.minDepth = 0.0f;
        app.depth.maxDepth = 1.0f;
        app.depth.nearZ = 0.1f;
        app.depth.farZ = 1000.0f;
        app.eye_speed = 0.5;
        for (int i = 0; i < 14; ++i) app.Frame();
        presenter.Stop();
        Check(gpu.executes > 0 && gpu.last[0].request.depth, std::string("eye prediction: frames generated with ") + eye);
        return gpu.last[0].request.shift[0];
    };
    const float velocity = shift_of(FrameGenSynthesisMode::kExtrapolate, "");
    const float damped = shift_of(FrameGenSynthesisMode::kExtrapolate, "damped:0.5");
    const float two = shift_of(FrameGenSynthesisMode::kExtrapolate, "two");
    Check(velocity > 1e-4f && std::abs(damped - 0.5f * velocity) < 0.02f * velocity,
          "eye prediction: damped:0.5 moves extrapolated frames' eyes half as far (" + std::to_string(damped) + " vs " +
              std::to_string(velocity) + ")");
    Check(std::abs(two - velocity) < 0.02f * velocity, "eye prediction: two carries steady movement on as velocity does");
    const float line = shift_of(FrameGenSynthesisMode::kInterpolate, "");
    const float line_damped = shift_of(FrameGenSynthesisMode::kInterpolate, "damped:0.5");
    Check(line < 0.0f && std::abs(line_damped - line) < 0.02f * -line,
          "eye prediction: interpolated frames keep their eyes on the line between the pair (" +
              std::to_string(line_damped) + " vs " + std::to_string(line) + ")");
}

// Engine motion vectors, stage 0 (VECTORXR_FRAMEGEN_ENGINE_MV=census): the
// layer hands each frame's record over in xrEndFrame and asks for its census
// right after. The census is taken once per frame while frames are
// generated (and never with the switch off), the early census at each depth
// release, and the records are forgotten with an abandoned frame or a
// destroyed swapchain.
void TestEngineMotionCensus() {
    const XrSwapchain depth_chain = reinterpret_cast<XrSwapchain>(0x21);
    const XrSwapchain vectors = reinterpret_cast<XrSwapchain>(0x31);
    struct Session {
        FrameGenPresenter presenter;
        GpuLog gpu;
        Runtime runtime;
        std::unique_ptr<App> app;
        std::uint64_t frames{0};
        FrameGenEngineBridge bridge{FrameGenEngineBridge::kNone};
    };
    auto start = [&](Session& session, bool census) {
        session.gpu.depth = true;
        session.gpu.engine = true;
        _putenv_s("VECTORXR_FRAMEGEN_ENGINE_MV", census ? "census" : "");
        StartPresenter(session.presenter, session.gpu, FrameGenSynthesisMode::kExtrapolate);
        _putenv_s("VECTORXR_FRAMEGEN_ENGINE_MV", "");
        session.presenter.TrackSwapchain(depth_chain, 20, 1,
                                         XR_SWAPCHAIN_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT);
        session.presenter.TrackSwapchain(vectors, kFloatFormat, 1,
                                         XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT);
        session.app = std::make_unique<App>(session.presenter, session.runtime);
        App& app = *session.app;
        app.depth.subImage.swapchain = depth_chain;
        app.depth.subImage.imageRect = {{0, 0}, {1200, 1200}};
        app.depth.maxDepth = 1.0f;
        app.depth.nearZ = 0.1f;
        app.depth.farZ = 1000.0f;
        // As the layer: the frame's record, then its census.
        app.before_end = [&session, vectors](XrTime time) {
            FrameGenEngineMotionFrame record;
            record.display_time = time;
            record.projection_frame = ++session.frames;
            for (std::uint32_t v = 0; v < 2; ++v) {
                FrameGenEngineMotionView view;
                view.view = v;
                view.source = FrameGenMotionSource::kSpaceWarpFb;
                view.vectors = {vectors, {{0, 0}, {800, 800}}, v};
                view.depth = session.app->depth.subImage;
                view.depth_is_khr = true;
                view.color = session.app->views[v].subImage;
                record.views.push_back(view);
            }
            record.complete = true;
            session.presenter.NoteEngineMotion(record, session.bridge);
            session.presenter.CaptureEngineMotion();
        };
    };

    {
        Session session;
        start(session, true);
        App& app = *session.app;
        app.Frame();
        Check(session.gpu.MotionCalls(false) == 0 && session.gpu.MotionCalls(true) == 0,
              "engine motion: nothing is read while frames pass straight through");
        for (int i = 0; i < 6; ++i) app.Frame();
        const int engaged = session.gpu.MotionCalls(false);
        Check(engaged > 0 && session.gpu.executes > 0, "engine motion: frames generated, the census is taken");
        for (int i = 0; i < 5; ++i) app.Frame();
        Check(session.gpu.MotionCalls(false) == engaged + 5, "engine motion: one census per frame end (" +
                                                                 std::to_string(session.gpu.MotionCalls(false)) + ")");
        {
            std::scoped_lock lock(session.gpu.motion_mutex);
            const auto& end = session.gpu.motion_calls.back();
            Check(end.size() == 2 && end[0].census_all && end[0].samples && !end[0].early && end[0].view == 0 &&
                      end[1].view == 1 && end[0].frame == session.frames && end[1].vectors.swapchain == vectors &&
                      end[1].vectors.array_index == 1 && end[1].vectors.rect.extent.width == 800,
                  "engine motion: both views' images, every one of them, sampled, for the frame ending");
        }
        Check(session.gpu.MotionCalls(true) > 0, "engine motion: the depth release takes the early census");
        {
            std::scoped_lock lock(session.gpu.motion_mutex);
            const auto early = std::find_if(session.gpu.motion_calls.rbegin(), session.gpu.motion_calls.rend(),
                                            [](const auto& jobs) { return jobs.front().early; });
            Check(early->size() == 2 && !early->front().samples && early->front().frame == session.frames,
                  "engine motion: the early census is of the frame ending next, its census only");
        }

        // An abandoned frame (the layer's hand-over failed after the record
        // was handed over): no census of it, and no early census before the
        // next record.
        const int ends = session.gpu.MotionCalls(false);
        const int earlies = session.gpu.MotionCalls(true);
        const XrFrameState state = app.Wait();
        app.Begin();
        app.Release();
        FrameGenEngineMotionFrame record;
        record.display_time = state.predictedDisplayTime;
        record.projection_frame = ++session.frames;
        record.views.resize(2);
        record.views[0].vectors = record.views[1].vectors = {vectors, {{0, 0}, {800, 800}}, 0};
        record.views[1].view = 1;
        session.presenter.NoteEngineMotion(record);
        session.presenter.AbandonFrame(state.predictedDisplayTime);
        session.presenter.CaptureEngineMotion();
        Check(session.gpu.MotionCalls(false) == ends && session.gpu.MotionCalls(true) == earlies + 1,
              "engine motion: an abandoned frame's record is forgotten");
        const XrFrameState next = app.Wait();
        app.Begin();
        app.Release();
        Check(session.gpu.MotionCalls(true) == earlies + 1, "engine motion: no early census without a record");
        Check(XR_SUCCEEDED(app.End(next.predictedDisplayTime)), "engine motion: the next frame ends");
        for (int i = 0; i < 3; ++i) app.Frame();
        Check(session.gpu.MotionCalls(false) > ends, "engine motion: the census resumes after an abandoned frame");

        // A motion vector swapchain destroyed: its records go with it.
        const int before_destroy = session.gpu.MotionCalls(true);
        Check(session.presenter.ForgetSwapchain(vectors), "engine motion: the swapchain is forgotten");
        const XrFrameState last = app.Wait();
        app.Begin();
        app.Release();
        Check(session.gpu.MotionCalls(true) == before_destroy,
              "engine motion: no early census of a destroyed swapchain's images");
        Check(XR_SUCCEEDED(app.End(last.predictedDisplayTime)), "engine motion: the frame ends");
        session.presenter.Stop();
        Check(!session.runtime.ordering_violation && !g_release_violation, "engine motion: calls stayed ordered");
    }

    // The switch off: the records are handed over, nothing is read.
    {
        Session session;
        start(session, false);
        for (int i = 0; i < 12; ++i) session.app->Frame();
        Check(session.gpu.executes > 0 && session.gpu.MotionCalls(false) == 0 && session.gpu.MotionCalls(true) == 0,
              "engine motion: nothing is read with the switch off");
        session.presenter.Stop();
    }

    // A Direct3D 11-bridged session: the game's depth stays its own, so
    // nothing is read there. A Vulkan-bridged one's runtime images hold the
    // game's vectors only behind the bridge's copies: the census is taken
    // only of images copied at a release (from stage 2) or handed over at the
    // frame's end (VECTORXR_FRAMEGEN_ENGINE_BRIDGE=end), never early, so
    // nothing is read here once the swapchains settled either.
    for (const FrameGenEngineBridge bridge : {FrameGenEngineBridge::kD3D11, FrameGenEngineBridge::kVulkan}) {
        const std::string name = bridge == FrameGenEngineBridge::kD3D11 ? "Direct3D 11" : "Vulkan";
        Session session;
        session.bridge = bridge;
        start(session, true);
        for (int i = 0; i < 12; ++i) session.app->Frame();
        std::this_thread::sleep_for(std::chrono::milliseconds(3100));
        for (int i = 0; i < 12; ++i) session.app->Frame();
        Check(session.gpu.executes > 0 && session.gpu.MotionCalls(false) == 0 && session.gpu.MotionCalls(true) == 0,
              "engine motion: nothing is read in a " + name + "-bridged census session");
        session.presenter.Stop();
    }
}

// Engine motion vectors, stage 1: the frame gates. A frame's record pairs
// with the record of the frame generated from before it (by the display
// time the game ended each with), never across an abandoned frame or a frame
// the layer handed no record over for (across one begun over and never ended,
// as Frame Generation's own continuity), and the frame may then calibrate
// unless Pivot's change to the views moved. With
// VECTORXR_FRAMEGEN_DEPTH_ENCODING_CHECK=1 a nearZ change takes the depth of
// the first frame after it only; with VECTORXR_FRAMEGEN_ENGINE_CUTS=1 a
// camera cut leaves its frame unmoved. Both are counted in the summary.
void TestEngineMotionGates() {
    const XrSwapchain depth_chain = reinterpret_cast<XrSwapchain>(0x21);
    const XrSwapchain vectors = reinterpret_cast<XrSwapchain>(0x31);
    struct Session {
        FrameGenPresenter presenter;
        GpuLog gpu;
        Runtime runtime;
        std::unique_ptr<App> app;
        std::uint64_t frames{0};  // the layer's projection frames
        bool alternate{false};    // a record at every other end only
        float delta_z{0.0f};      // the next record's appSpaceDeltaPose (meters ahead)
        float pivot_x{0.0f};      // Pivot's change: the game rendered this far left of the pose declared
        // The frame generated from last: whether it may calibrate, and with depth and moved.
        bool Calibrate() const { return gpu.last.size() == 2 && gpu.last[0].request.engine_calibrate && gpu.last[1].request.engine_calibrate; }
    };
    auto start = [&](Session& session, const char* check, const char* cuts, Logger* logger = nullptr) {
        session.gpu.depth = true;
        _putenv_s("VECTORXR_FRAMEGEN_DEPTH_ENCODING_CHECK", check);
        _putenv_s("VECTORXR_FRAMEGEN_ENGINE_CUTS", cuts);
        StartPresenter(session.presenter, session.gpu, FrameGenSynthesisMode::kExtrapolate, kFormat, kAppUsage,
                       FrameGenMultiplier::k2, logger);
        _putenv_s("VECTORXR_FRAMEGEN_DEPTH_ENCODING_CHECK", "");
        _putenv_s("VECTORXR_FRAMEGEN_ENGINE_CUTS", "");
        session.presenter.TrackSwapchain(depth_chain, 20, 1,
                                         XR_SWAPCHAIN_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT);
        session.presenter.TrackSwapchain(vectors, kFloatFormat, 1,
                                         XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT);
        session.app = std::make_unique<App>(session.presenter, session.runtime);
        App& app = *session.app;
        app.depth.subImage.swapchain = depth_chain;
        app.depth.subImage.imageRect = {{0, 0}, {1200, 1200}};
        app.depth.maxDepth = 1.0f;
        app.depth.nearZ = 0.1f;
        app.depth.farZ = 1000.0f;
        // As the layer: the frame's record, with the poses the game rendered
        // with (before Pivot's change).
        app.before_end = [&session, vectors](XrTime time) {
            ++session.frames;
            if (session.alternate && session.frames % 2) return;
            App& app = *session.app;
            FrameGenEngineMotionFrame record;
            record.display_time = time;
            record.projection_frame = session.frames;
            for (std::uint32_t v = 0; v < 2; ++v) {
                FrameGenEngineMotionView view;
                view.view = v;
                view.source = FrameGenMotionSource::kSpaceWarpFb;
                view.vectors = {vectors, {{0, 0}, {800, 800}}, v};
                view.depth = app.depth.subImage;
                view.depth_is_khr = true;
                view.color = app.views[v].subImage;
                view.depth_encoding = {app.depth.minDepth, app.depth.maxDepth, app.depth.nearZ, app.depth.farZ};
                view.app_delta.position.z = session.delta_z;
                const XrPosef& pose = app.views[v].pose;
                view.game.orientation = {pose.orientation.x, pose.orientation.y, pose.orientation.z, pose.orientation.w};
                view.game.position = {pose.position.x - session.pivot_x, pose.position.y, pose.position.z};
                record.views.push_back(view);
            }
            record.complete = true;
            session.delta_z = 0.0f;
            session.presenter.NoteEngineMotion(record);
        };
    };
    // A frame Frame Generation generates from (what the backend was last
    // asked is that frame's).
    const auto step = [](Session& session, const std::string& what) {
        const int executes = session.gpu.executes;
        session.app->Frame();
        Check(session.gpu.executes > executes, "engine gates: " + what + ": the frame is generated from");
    };

    // Records every frame: once paired, frames may calibrate.
    {
        Session session;
        start(session, "", "");
        App& app = *session.app;
        for (int i = 0; i < 8; ++i) app.Frame();
        step(session, "steady");
        Check(session.Calibrate(), "engine gates: paired frames may calibrate");

        // An abandoned frame (its record handed over, its end never came):
        // the next frame generated from pairs with nothing, the one after
        // with it.
        const XrFrameState state = app.Wait();
        app.Begin();
        app.Release();
        FrameGenEngineMotionFrame record;
        record.display_time = state.predictedDisplayTime;
        record.projection_frame = ++session.frames;
        record.views.resize(2);
        record.views[1].view = 1;
        for (auto& view : record.views) view.vectors = {vectors, {{0, 0}, {800, 800}}, view.view};
        record.complete = true;
        session.presenter.NoteEngineMotion(record);
        session.presenter.AbandonFrame(state.predictedDisplayTime);
        const int executes = session.gpu.executes;
        for (int i = 0; i < 10 && session.gpu.executes == executes; ++i) app.Frame();
        Check(session.gpu.executes > executes && !session.Calibrate(), "engine gates: no pair across an abandoned frame");
        step(session, "after an abandoned frame");
        Check(session.Calibrate(), "engine gates: paired again after an abandoned frame");

        // Frames begun over and never ended (OpenComposite asking for poses
        // twice): Frame Generation bridges each, and the frames on either side
        // still pair. (The first frame ended over an open one passes through,
        // and the one after it follows no frame generated from.)
        XrFrameBeginInfo begin{XR_TYPE_FRAME_BEGIN_INFO};
        bool bridged = true;
        for (int i = 0; i < 5; ++i) {
            app.Wait();
            Check(session.presenter.BeginFrame(kSession, &begin, app.calls) == XR_SUCCESS, "engine gates: begin");
            const XrFrameState over = app.Wait();
            Check(session.presenter.BeginFrame(kSession, &begin, app.calls) == XR_FRAME_DISCARDED,
                  "engine gates: the begin over an open frame discards it");
            app.Release();
            const int before = session.gpu.executes;
            Check(XR_SUCCEEDED(app.End(over.predictedDisplayTime)), "engine gates: the frame begun over ends");
            if (i >= 2) bridged = bridged && session.gpu.executes > before && session.Calibrate();
        }
        Check(bridged, "engine gates: frames pair across a frame begun over and never ended");

        // A record at every other end: a frame without one of its own never
        // takes the one before as its own, nor pairs with it later.
        session.alternate = true;
        step(session, "alternate records"); // may still pair with the frame before
        bool calibrated = false;
        for (int i = 0; i < 6; ++i) {
            step(session, "alternate records");
            calibrated = calibrated || session.Calibrate();
        }
        Check(!calibrated, "engine gates: records pair only as their frames do (by display time)");
        session.alternate = false;
        step(session, "records again");
        step(session, "records again");
        Check(session.Calibrate(), "engine gates: paired again with a record each frame");

        // Pivot's change: once moved, then held (calibrating again), then
        // moving every frame.
        session.pivot_x = 0.1f;
        step(session, "Pivot");
        Check(!session.Calibrate(), "engine gates: Pivot's change moved: no calibration");
        step(session, "Pivot");
        Check(session.Calibrate(), "engine gates: Pivot's change held: calibrating again");
        calibrated = false;
        for (int i = 0; i < 4; ++i) {
            session.pivot_x += 0.001f;
            step(session, "Pivot moving");
            calibrated = calibrated || session.Calibrate();
        }
        Check(!calibrated, "engine gates: no calibration while Pivot's change moves 1 mm a frame");

        // Without the check, a nearZ change keeps the depth (decoded as the
        // frame before described it), and no frame calibrates around it.
        session.pivot_x = 0.0f;
        step(session, "Pivot off");
        step(session, "Pivot off");
        Check(session.Calibrate(), "engine gates: calibrating before the nearZ change");
        app.depth.nearZ = 0.2f;
        step(session, "nearZ");
        Check(session.gpu.last[0].request.depth && session.gpu.last[1].request.depth && !session.Calibrate(),
              "engine gates: without the check, a nearZ change keeps the depth, uncalibrated");
        step(session, "nearZ");
        Check(!session.Calibrate(), "engine gates: nor the frame after the nearZ change");
        step(session, "nearZ");
        Check(session.Calibrate(), "engine gates: calibrating again two frames after the nearZ change");

        // A camera cut without the switch: counted, the frames still moved.
        session.delta_z = 60.0f;
        step(session, "cut");
        Check(session.gpu.last[0].request.synthesize && !session.Calibrate(),
              "engine gates: without the switch, a cut's frame is still moved, uncalibrated");
        session.presenter.Stop();
        Check(!session.runtime.ordering_violation && !g_release_violation, "engine gates: calls stayed ordered");
    }

    // VECTORXR_FRAMEGEN_DEPTH_ENCODING_CHECK=1 and VECTORXR_FRAMEGEN_ENGINE_CUTS=1,
    // and the summary's line.
    {
        const std::filesystem::path directory = std::filesystem::temp_directory_path() /
                                                ("vectorxr-presenter-gates-" + std::to_string(GetCurrentProcessId()));
        std::error_code ignored;
        std::filesystem::remove_all(directory, ignored);
        auto logger = std::make_unique<Logger>();
        logger->Initialize(directory / "gates.log");
        Session session;
        start(session, "1", "1", logger.get());
        session.presenter.SetSummaryInterval(100ms);
        App& app = *session.app;
        for (int i = 0; i < 8; ++i) app.Frame();
        step(session, "switches on");
        Check(session.gpu.last[0].request.depth && session.gpu.last[0].request.synthesize,
              "engine gates: depth and motion before the changes");
        app.depth.nearZ = 0.2f;
        step(session, "checked nearZ");
        Check(!session.gpu.last[0].request.depth && !session.gpu.last[1].request.depth,
              "engine gates: the depth decoded as the frame before described it is not used");
        {
            // The frame after it without its depth captured (as where the
            // capture fails): no capture, nothing to check against the
            // change, which was the frame before's.
            const int executes = session.gpu.executes;
            const XrFrameState state = app.Wait();
            app.Begin();
            app.image = (app.image + 1) % 3;
            for (const XrSwapchain swapchain : {kLeft, kRight}) {
                session.presenter.NoteRelease(swapchain, app.image);
                session.presenter.CaptureOnRelease(swapchain, app.image);
            }
            Check(XR_SUCCEEDED(app.End(state.predictedDisplayTime)) && session.gpu.executes > executes,
                  "engine gates: a frame without its depth captured is generated from");
            Check(session.gpu.last[0].request.depth && session.gpu.last[1].request.depth,
                  "engine gates: a frame without its depth captured counts no change");
        }
        step(session, "checked nearZ");
        Check(session.gpu.last[0].request.depth && session.gpu.last[1].request.depth,
              "engine gates: the next frame's depth is used again");
        session.delta_z = 60.0f;
        step(session, "cut");
        Check(!session.gpu.last[0].request.synthesize && !session.gpu.last[1].request.synthesize,
              "engine gates: nothing is moved across a camera cut");
        step(session, "cut");
        Check(session.gpu.last[0].request.synthesize, "engine gates: frames after the cut are moved again");
        std::this_thread::sleep_for(150ms);
        app.Frame();
        session.presenter.Stop();
        const std::filesystem::path path = logger->ActiveLogPath();
        logger.reset(); // flushed
        std::ifstream file(path);
        // Summed over the summaries (a slow run may split the frames).
        int summaries = 0;
        int flips = 0;
        int cuts = 0;
        bool named = true;
        bool research = false;
        const auto count = [](const std::string& line, const std::string& key) {
            const std::size_t at = line.find(key);
            return at == std::string::npos ? 0 : std::stoi(line.substr(at + key.size()));
        };
        for (std::string line; std::getline(file, line);) {
            if (line.find("Frame Generation engine motion (") != std::string::npos) {
                ++summaries;
                flips += count(line, "flips=");
                cuts += count(line, "cuts=");
                named = named &&
                        line.find("(noStruct/skip/pairing/cut/decode/recreate/settle/uncaptured/oneEye)") != std::string::npos;
            }
            research = research || line.find("VECTORXR_FRAMEGEN_ENGINE_CUTS=1 (research)") != std::string::npos;
        }
        file.close();
        std::filesystem::remove_all(directory, ignored);
        Check(research, "engine gates: the switches are logged at the start");
        Check(summaries > 0 && named && flips == 1 && cuts == 1,
              "engine gates: the summaries count the nearZ change and the cut (" + std::to_string(summaries) +
                  " summaries, flips " + std::to_string(flips) + ", cuts " + std::to_string(cuts) + ")");
    }
}

// Engine motion vectors, stage 2 (VECTORXR_FRAMEGEN_ENGINE_MV=capture). A game
// that never releases its motion vector images (MSFS) has them captured at
// each frame's end, after both views' colors (their pair), with a census of
// every image while the tracker is unsure, and no early census is taken; the
// backend keeps raw fields (FrameGenTuning::engine_mode) only once a frame
// came with vectors, analysed just in time. A game releasing them (the
// specification's way) has them captured at the release, with the released
// index, paired with the color released before them or else the next one,
// and the frame's end leaves those views be, unless the backend left them
// out. Their swapchain is never one the layer holds calls back for
// (CapturesFrom), the release captures stop with an abandoned frame or the
// swapchain gone, and a device-removed sentinel keeps the switch off.
void TestEngineMotionCapture() {
    const XrSwapchain depth_chain = reinterpret_cast<XrSwapchain>(0x21);
    const XrSwapchain vectors = reinterpret_cast<XrSwapchain>(0x31);
    enum class Released { kNever, kAfterColor, kBeforeColor };
    struct Session {
        FrameGenPresenter presenter;
        GpuLog gpu;
        Runtime runtime;
        std::unique_ptr<App> app;
        std::uint64_t frames{0};
        Released released{Released::kNever};
        std::uint32_t vector_image{0}; // the image the game released last
        bool records{true};            // the frames carry the structures
    };
    auto start = [&](Session& session, const char* image = "") {
        session.gpu.depth = true;
        session.gpu.engine = true;
        _putenv_s("VECTORXR_FRAMEGEN_ENGINE_MV", "capture");
        _putenv_s("VECTORXR_FRAMEGEN_ENGINE_MV_IMAGE", image);
        StartPresenter(session.presenter, session.gpu, FrameGenSynthesisMode::kExtrapolate);
        _putenv_s("VECTORXR_FRAMEGEN_ENGINE_MV", "");
        _putenv_s("VECTORXR_FRAMEGEN_ENGINE_MV_IMAGE", "");
        session.presenter.TrackSwapchain(depth_chain, 20, 1,
                                         XR_SWAPCHAIN_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT);
        session.presenter.TrackSwapchain(vectors, kFloatFormat, 1,
                                         XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT);
        session.app = std::make_unique<App>(session.presenter, session.runtime);
        App& app = *session.app;
        app.depth.subImage.swapchain = depth_chain;
        app.depth.subImage.imageRect = {{0, 0}, {1200, 1200}};
        app.depth.maxDepth = 1.0f;
        app.depth.nearZ = 0.1f;
        app.depth.farZ = 1000.0f;
        // The game's release of its motion vector images, as the layer
        // hands it over: before its colors or after them.
        auto release_vectors = [&session, vectors] {
            session.vector_image = (session.vector_image + 1) % 3;
            session.presenter.NoteRelease(vectors, session.vector_image);
            session.presenter.CaptureOnRelease(vectors, session.vector_image);
        };
        app.before_release = [&session, release_vectors] {
            if (session.released == Released::kBeforeColor) release_vectors();
        };
        // As the layer: the frame's record, then its capture.
        app.before_end = [&session, vectors, release_vectors](XrTime time) {
            if (session.released == Released::kAfterColor) release_vectors();
            if (!session.records) return;
            FrameGenEngineMotionFrame record;
            record.display_time = time;
            record.projection_frame = ++session.frames;
            for (std::uint32_t v = 0; v < 2; ++v) {
                FrameGenEngineMotionView view;
                view.view = v;
                view.source = FrameGenMotionSource::kSpaceWarpFb;
                view.vectors = {vectors, {{0, 0}, {1280, 1280}}, v};
                view.depth = session.app->depth.subImage;
                view.depth_is_khr = true;
                view.color = session.app->views[v].subImage;
                record.views.push_back(view);
            }
            record.complete = true;
            session.presenter.NoteEngineMotion(record);
            session.presenter.CaptureEngineMotion();
        };
    };
    auto calls = [](Session& session) {
        std::scoped_lock lock(session.gpu.motion_mutex);
        return session.gpu.motion_calls;
    };

    // Never released: captured at each frame's end, after its colors.
    {
        Session session;
        start(session);
        for (int i = 0; i < 12; ++i) session.app->Frame();
        Check(session.gpu.executes > 0 && session.gpu.tuning.engine_mode == FrameGenEngineMode::kCensus,
              "engine capture: no raw fields for frames generated other than just in time");
        const auto made = calls(session);
        Check(made.size() > 4 && session.gpu.MotionCalls(true) == 0,
              "engine capture: a capture per frame end, no early census");
        bool jobs_right = true;
        for (const auto& jobs : made) {
            jobs_right = jobs_right && jobs.size() == 2 && jobs[0].capture && jobs[1].capture && !jobs[0].samples &&
                         jobs[0].census_all && !jobs[0].pair_next && !jobs[0].released && jobs[1].vectors.array_index == 1;
        }
        Check(jobs_right, "engine capture: both views captured at the end, every image's census while unsure");
        bool paired = true;
        {
            std::scoped_lock lock(session.gpu.motion_mutex);
            for (std::size_t i = 1; i < session.gpu.motion_captures.size(); ++i) {
                paired = paired && session.gpu.motion_captures[i] - session.gpu.motion_captures[i - 1] == 2;
            }
        }
        Check(paired, "engine capture: each frame's vectors are captured after both its colors (their pair)");
        Check(!session.presenter.CapturesFrom(vectors) && session.presenter.CapturesFrom(kLeft),
              "engine capture: the motion vector swapchain is never one the layer holds calls back for");
        session.presenter.Stop();
    }

    // Just in time: the raw fields are asked for once a frame came with
    // vectors (a bridged session, or a game sending none, never does).
    {
        Session session;
        session.gpu.threaded = session.gpu.jit = true;
        session.runtime.paced = true;
        session.records = false;
        start(session);
        for (int i = 0; i < 12 || (session.gpu.executes == 0 && i < 200); ++i) session.app->Frame();
        Check(session.gpu.executes > 0 && session.gpu.tuning.engine_mode == FrameGenEngineMode::kCensus,
              "engine capture: no raw fields while no frame came with vectors");
        session.records = true;
        const int executes = session.gpu.executes;
        for (int i = 0; i < 12 || (session.gpu.executes <= executes + 1 && i < 200); ++i) session.app->Frame();
        Check(session.gpu.executes > executes + 1 && session.gpu.tuning.engine_mode == FrameGenEngineMode::kCapture,
              "engine capture: raw fields once a frame came with vectors, just in time");
        session.presenter.Stop();
        Check(!session.runtime.ordering_violation && !g_release_violation, "engine capture: just in time, calls stayed ordered");
    }

    // VECTORXR_FRAMEGEN_ENGINE_MV_IMAGE=2: that image, every image's census
    // every 30th frame only.
    {
        Session session;
        start(session, "2");
        for (int i = 0; i < 40; ++i) session.app->Frame();
        bool image = true;
        int all = 0;
        for (const auto& jobs : calls(session)) {
            image = image && jobs.front().vectors.image_index == 2;
            all += jobs.front().census_all ? 1 : 0;
            image = image && jobs.front().census_all == (jobs.front().frame % 30 == 0);
        }
        Check(image && all == 1, "engine capture: the image the switch names, all images every 30th frame");
        session.presenter.Stop();
    }

    // An image the game acquired (its next frame's, early) is its own until
    // its release: every job names it, and the backend leaves it alone.
    {
        Session session;
        start(session);
        for (int i = 0; i < 4; ++i) session.app->Frame();
        session.presenter.NoteAcquire(vectors, 2);
        const std::size_t acquired_from = calls(session).size();
        for (int i = 0; i < 4; ++i) session.app->Frame();
        session.presenter.NoteRelease(vectors, 2);
        const std::size_t released_from = calls(session).size();
        for (int i = 0; i < 4; ++i) session.app->Frame();
        const auto made = calls(session);
        bool named = made.size() > released_from && released_from > acquired_from;
        for (std::size_t i = acquired_from; i < made.size() && named; ++i) {
            const std::uint32_t expected = i < released_from ? 0b100u : 0u;
            named = made[i].size() == 2 && made[i][0].acquired == expected && made[i][1].acquired == expected;
        }
        Check(named, "engine capture: the image the game holds is named in every job until its release");
        session.presenter.Stop();
    }

    // Released after the colors: captured at the release with its index,
    // paired with the colors captured before; the frame's end leaves them.
    for (const Released when : {Released::kAfterColor, Released::kBeforeColor}) {
        const std::string order = when == Released::kAfterColor ? "after" : "before";
        Session session;
        start(session);
        session.released = when;
        for (int i = 0; i < 12; ++i) session.app->Frame();
        const std::size_t before = calls(session).size();
        for (int i = 0; i < 6; ++i) session.app->Frame();
        const auto made = calls(session);
        bool released = made.size() == before + 6;
        for (std::size_t i = before; i < made.size() && released; ++i) {
            const auto& jobs = made[i];
            released = jobs.size() == 2 && jobs[0].capture && jobs[0].released && jobs[0].vectors.image_index == *jobs[0].released &&
                       jobs[1].vectors.array_index == 1 && !jobs[0].census_all &&
                       jobs[0].pair_next == (when == Released::kBeforeColor);
        }
        Check(released, "engine capture: vectors released " + order +
                            " their colors are captured at the release, with its index, and not again at the end");
        Check(made.back()[0].vectors.image_index == session.vector_image,
              "engine capture: the index captured is the one released");
        Check(!session.presenter.CapturesFrom(vectors),
              "engine capture: released vectors never make their swapchain one the layer holds calls back for");

        // Vectors the backend left out at their release (not set up for
        // them) are captured again at the frame's end, with every image's
        // census (the tracker unsure), the release's census without.
        session.gpu.engine_unready = true;
        const std::size_t left_out = calls(session).size();
        for (int i = 0; i < 3; ++i) session.app->Frame();
        session.gpu.engine_unready = false;
        const auto retried = calls(session);
        bool again = retried.size() == left_out + 6;
        for (std::size_t i = left_out; i + 1 < retried.size() && again; i += 2) {
            again = !retried[i][0].census_all && retried[i][0].vectors.image_index == *retried[i][0].released &&
                    retried[i + 1].size() == 2 && retried[i + 1][0].census_all;
        }
        Check(again, "engine capture: vectors released " + order +
                         " their colors but left out by the backend are captured again at the frame's end");

        // An abandoned frame: its release is not captured at the release
        // (the record it was named by is gone).
        const XrFrameState state = session.app->Wait();
        session.app->Begin();
        session.app->Release();
        session.presenter.AbandonFrame(state.predictedDisplayTime);
        const std::size_t abandoned = calls(session).size();
        const XrFrameState next = session.app->Wait();
        session.app->Begin();
        session.app->Release();
        if (when == Released::kAfterColor) {
            session.vector_image = (session.vector_image + 1) % 3;
            session.presenter.NoteRelease(vectors, session.vector_image);
            session.presenter.CaptureOnRelease(vectors, session.vector_image);
        }
        Check(calls(session).size() == abandoned, "engine capture: no capture at a release after an abandoned frame");
        session.released = Released::kNever;
        Check(XR_SUCCEEDED(session.app->End(next.predictedDisplayTime)), "engine capture: the frame ends");
        session.released = when;

        // The swapchain destroyed: nothing names it any more.
        for (int i = 0; i < 3; ++i) session.app->Frame();
        Check(session.presenter.ForgetSwapchain(vectors), "engine capture: the swapchain is forgotten");
        const std::size_t forgotten = calls(session).size();
        session.vector_image = (session.vector_image + 1) % 3;
        session.presenter.NoteRelease(vectors, session.vector_image);
        session.presenter.CaptureOnRelease(vectors, session.vector_image);
        Check(calls(session).size() == forgotten, "engine capture: no capture of a destroyed swapchain's release");
        session.presenter.Stop();
        Check(!session.runtime.ordering_violation && !g_release_violation, "engine capture: calls stayed ordered");
    }

    // A device removed right after a session read this game's vectors: the
    // next session reads none until the file is deleted.
    {
        const std::filesystem::path removed = FrameGenEngineRemovedPath();
        std::error_code ignored;
        std::filesystem::create_directories(removed.parent_path(), ignored);
        std::ofstream(removed) << "test\n";
        {
            Session session;
            start(session);
            for (int i = 0; i < 12; ++i) session.app->Frame();
            Check(session.gpu.executes > 0 && calls(session).empty() &&
                      session.gpu.tuning.engine_mode == FrameGenEngineMode::kOff,
                  "engine capture: the device-removed sentinel keeps the switch off");
            session.presenter.Stop();
        }
        std::filesystem::remove(removed, ignored);
        Session session;
        start(session);
        for (int i = 0; i < 12; ++i) session.app->Frame();
        Check(!calls(session).empty(), "engine capture: deleting the sentinel lets the switch work again");
        session.presenter.Stop();
    }
}

// Engine motion vectors through the Vulkan bridge (stage 9). Its runtime
// images hold the game's vectors only behind the bridge's copies, which the
// layer makes in xrEndFrame before the frame's record. Nothing is read, and
// the bridge is not asked to hand images back (NoteEngineMotion false), until
// 3 s after the game last made a swapchain; then vectors released for a
// frame are captured where the layer hands their release over, as that
// frame's, and its end captures nothing more. With
// VECTORXR_FRAMEGEN_ENGINE_BRIDGE=end, vectors the game never releases are
// captured at the frame's end only where the hand-over copied the image they
// are in (every image handed over while the census reads them all); with =0
// the records are dropped. A Vulkan game's XR_FB_space_warp vectors are
// expected in Vulkan's NDC (y down).
void TestEngineMotionBridge() {
    const XrSwapchain depth_chain = reinterpret_cast<XrSwapchain>(0x21);
    const XrSwapchain vectors = reinterpret_cast<XrSwapchain>(0x31);
    struct Session {
        FrameGenPresenter presenter;
        GpuLog gpu;
        Runtime runtime;
        std::unique_ptr<App> app;
        std::uint64_t frames{0};
        bool release{true};            // the game releases its vectors (after its colors)
        std::uint32_t vector_image{0}; // the image it released last
        int read{0};                   // records NoteEngineMotion said are read
        // The hand-over's calls, and the images it copies (bits).
        std::vector<std::vector<std::pair<XrSwapchain, std::uint32_t>>> handed;
        std::uint32_t copies{7};
    };
    auto start = [&](Session& session, const char* mode, const char* bridge) {
        session.gpu.depth = true;
        session.gpu.engine = true;
        _putenv_s("VECTORXR_FRAMEGEN_ENGINE_MV", mode);
        _putenv_s("VECTORXR_FRAMEGEN_ENGINE_BRIDGE", bridge);
        StartPresenter(session.presenter, session.gpu, FrameGenSynthesisMode::kExtrapolate);
        _putenv_s("VECTORXR_FRAMEGEN_ENGINE_MV", "");
        _putenv_s("VECTORXR_FRAMEGEN_ENGINE_BRIDGE", "");
        session.presenter.TrackSwapchain(depth_chain, 20, 1,
                                         XR_SWAPCHAIN_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT);
        session.presenter.TrackSwapchain(vectors, kFloatFormat, 1,
                                         XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT);
        session.app = std::make_unique<App>(session.presenter, session.runtime);
        App& app = *session.app;
        app.depth.subImage.swapchain = depth_chain;
        app.depth.subImage.imageRect = {{0, 0}, {1200, 1200}};
        app.depth.maxDepth = 1.0f;
        app.depth.nearZ = 0.1f;
        app.depth.farZ = 1000.0f;
        // As the layer in a Vulkan-bridged session: the frame's releases
        // handed over (the bridge's copies, then their captures), then the
        // frame's record, then the frame's end with the bridge's hand-over.
        app.before_end = [&session, vectors](XrTime time) {
            if (session.release) {
                session.vector_image = (session.vector_image + 1) % 3;
                session.presenter.NoteRelease(vectors, session.vector_image);
                session.presenter.CaptureOnRelease(vectors, session.vector_image);
            }
            FrameGenEngineMotionFrame record;
            record.display_time = time;
            record.projection_frame = ++session.frames;
            for (std::uint32_t v = 0; v < 2; ++v) {
                FrameGenEngineMotionView view;
                view.view = v;
                view.source = FrameGenMotionSource::kSpaceWarpFb;
                view.vectors = {vectors, {{0, 0}, {1280, 1280}}, v};
                view.depth = session.app->depth.subImage;
                view.depth_is_khr = true;
                view.color = session.app->views[v].subImage;
                record.views.push_back(view);
            }
            record.complete = true;
            session.read += session.presenter.NoteEngineMotion(record, FrameGenEngineBridge::kVulkan) ? 1 : 0;
            session.presenter.CaptureEngineMotion([&session](const auto& images) {
                session.handed.push_back(images);
                std::vector<bool> copied;
                for (const auto& image : images) copied.push_back(((session.copies >> image.second) & 1u) != 0);
                return copied;
            });
        };
    };
    auto calls = [](Session& session) {
        std::scoped_lock lock(session.gpu.motion_mutex);
        return session.gpu.motion_calls;
    };
    const auto settle = [] { std::this_thread::sleep_for(std::chrono::milliseconds(3100)); };

    // Released: nothing while the swapchains settle, then each release
    // captured as its own frame's, with its index, and nothing at the end.
    {
        Session session;
        start(session, "observe", "");
        for (int i = 0; i < 12; ++i) session.app->Frame();
        Check(session.gpu.executes > 0 && calls(session).empty() && session.read == 0,
              "engine bridge: nothing read, nothing handed back, while the swapchains settle");
        settle();
        for (int i = 0; i < 12; ++i) session.app->Frame();
        const auto made = calls(session);
        Check(!made.empty() && session.read > 0 && session.handed.empty(),
              "engine bridge: settled, the vectors are read at their releases and handed back, no hand-over at the end");
        bool released = true;
        for (const auto& jobs : made) {
            released = released && jobs.size() == 2 && jobs[0].capture && jobs[0].released &&
                       jobs[0].vectors.image_index == *jobs[0].released && !jobs[0].census_all &&
                       jobs[1].vectors.array_index == 1;
        }
        Check(released, "engine bridge: only the releases are captured, with their index");
        Check(made.back()[0].frame == session.frames && made.back()[0].vectors.image_index == session.vector_image,
              "engine bridge: a release handed over in xrEndFrame is captured as that frame's vectors");
        {
            std::scoped_lock lock(session.gpu.motion_mutex);
            Check(session.gpu.prior && session.gpu.prior->gain[0] == 1.0f && session.gpu.prior->gain[1] == -1.0f,
                  "engine bridge: a Vulkan game's XR_FB_space_warp vectors are expected in Vulkan's NDC, y down");
        }

        // A swapchain made again (Star Citizen's world entry): nothing read
        // until it settled.
        session.presenter.TrackSwapchain(reinterpret_cast<XrSwapchain>(0x41), kFormat, 1, kAppUsage);
        const std::size_t before = calls(session).size();
        const int read = session.read;
        for (int i = 0; i < 6; ++i) session.app->Frame();
        Check(calls(session).size() == before && session.read == read,
              "engine bridge: nothing read while a new swapchain settles");
        settle();
        for (int i = 0; i < 6; ++i) session.app->Frame();
        Check(calls(session).size() > before && session.read > read, "engine bridge: read again once it settled");
        // The validator disabled them: not read from its next frame on (the
        // layer then has the bridge give nothing back early).
        session.gpu.engine_disabled = true;
        session.app->Frame();
        const int disabled = session.read;
        for (int i = 0; i < 6; ++i) session.app->Frame();
        Check(session.read == disabled, "engine bridge: vectors the validator disabled are not read");
        session.gpu.engine_disabled = false;
        session.presenter.Stop();
        Check(!session.runtime.ordering_violation && !g_release_violation, "engine bridge: calls stayed ordered");
    }

    // =end, never released: handed over at the frame's end, every image
    // while the census reads every one, captured only where copied.
    {
        Session session;
        session.release = false;
        start(session, "capture", "end");
        for (int i = 0; i < 12; ++i) session.app->Frame();
        Check(session.handed.empty() && calls(session).empty(), "engine bridge: no hand-over while the swapchains settle");
        settle();
        for (int i = 0; i < 12; ++i) session.app->Frame();
        const auto made = calls(session);
        Check(!session.handed.empty() && !made.empty() && session.read > 0,
              "engine bridge: never released, the vectors are handed over and captured at the frame's end");
        const auto& handed = session.handed.back();
        const auto& jobs = made.back();
        bool all = handed.size() == 6;
        for (std::uint32_t k = 0; k < 6 && all; ++k) all = handed[k] == std::make_pair(vectors, k % 3);
        Check(jobs.size() == 2 && jobs[0].census_all && !jobs[0].released && jobs[0].image_count == 3 && all,
              "engine bridge: while the census reads every image, every image of both views is handed over");
        // One image not copied (the bridge's first hand-over of it, or a
        // stalled queue): the census reads the chosen image alone, where it
        // was copied, and a view whose chosen image it is is not read.
        session.copies = 3;
        std::size_t copied = calls(session).size();
        for (int i = 0; i < 12; ++i) session.app->Frame();
        bool chosen_alone = calls(session).size() > copied;
        for (std::size_t c = copied; c < calls(session).size(); ++c) {
            for (const FrameGenMotionJob& job : calls(session)[c]) {
                chosen_alone = chosen_alone && !job.census_all && !job.samples && job.vectors.image_index != 2;
            }
        }
        Check(chosen_alone, "engine bridge: an image left out of a hand-over is not read, nor every image's census");
        session.copies = 0;
        copied = calls(session).size();
        const std::size_t asked = session.handed.size();
        for (int i = 0; i < 4; ++i) session.app->Frame();
        Check(calls(session).size() == copied && session.handed.size() > asked,
              "engine bridge: an image the hand-over did not copy is not read");
        session.presenter.Stop();
    }

    // =0: the records are dropped, nothing read.
    {
        Session session;
        start(session, "capture", "0");
        for (int i = 0; i < 6; ++i) session.app->Frame();
        settle();
        for (int i = 0; i < 12; ++i) session.app->Frame();
        Check(session.gpu.executes > 0 && calls(session).empty() && session.read == 0 && session.handed.empty(),
              "engine bridge: VECTORXR_FRAMEGEN_ENGINE_BRIDGE=0 reads nothing");
        session.presenter.Stop();
    }
}

// Engine motion vectors, stage 5 (VECTORXR_FRAMEGEN_ENGINE_MV=assist): the
// backend runs at kAssist, the flow at the hardware's level where the
// hardware is chosen, with the filters' and the tint's switches
// (VECTORXR_FRAMEGEN_ENGINE_FILTER, _COCKPIT, _TINT). A config reload reads
// them again: Assist and Observe swap from the next real frame, the level as
// the session started; another mode waits for the next session.
void TestEngineMotionAssist() {
    const XrSwapchain depth_chain = reinterpret_cast<XrSwapchain>(0x21);
    const XrSwapchain vectors = reinterpret_cast<XrSwapchain>(0x31);
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    gpu.depth = gpu.engine = gpu.threaded = gpu.jit = true;
    runtime.paced = true;
    _putenv_s("VECTORXR_FRAMEGEN_ENGINE_MV", "assist");
    _putenv_s("VECTORXR_FRAMEGEN_ENGINE_FILTER", "1");
    StartPresenter(presenter, gpu, FrameGenSynthesisMode::kExtrapolate);
    FrameGenResolvedSettings settings;
    settings.enabled = true;
    settings.synthesis_mode = FrameGenSynthesisMode::kExtrapolate;
    settings.multiplier = FrameGenMultiplier::k2;
    settings.motion_estimation = FrameGenMotionEstimation::kHardware;
    presenter.Configure(settings);
    _putenv_s("VECTORXR_FRAMEGEN_ENGINE_MV", "");
    _putenv_s("VECTORXR_FRAMEGEN_ENGINE_FILTER", "");
    // A config reload with the research switches as they are then.
    const auto reload = [&](const char* mode, const char* filter, const char* tint) {
        _putenv_s("VECTORXR_FRAMEGEN_ENGINE_MV", mode);
        _putenv_s("VECTORXR_FRAMEGEN_ENGINE_FILTER", filter);
        _putenv_s("VECTORXR_FRAMEGEN_ENGINE_TINT", tint);
        presenter.Configure(settings);
        _putenv_s("VECTORXR_FRAMEGEN_ENGINE_MV", "");
        _putenv_s("VECTORXR_FRAMEGEN_ENGINE_FILTER", "");
        _putenv_s("VECTORXR_FRAMEGEN_ENGINE_TINT", "");
    };
    presenter.TrackSwapchain(depth_chain, 20, 1, XR_SWAPCHAIN_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT);
    presenter.TrackSwapchain(vectors, kFloatFormat, 1, XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT);
    App app(presenter, runtime);
    app.depth.subImage.swapchain = depth_chain;
    app.depth.subImage.imageRect = {{0, 0}, {1200, 1200}};
    app.depth.maxDepth = 1.0f;
    app.depth.nearZ = 0.1f;
    app.depth.farZ = 1000.0f;
    // Each frame's vectors, as the layer notes them at its xrEndFrame.
    const auto note = [&](FrameGenPresenter& target, const App& source, XrTime time, std::uint64_t frame) {
        FrameGenEngineMotionFrame record;
        record.display_time = time;
        record.projection_frame = frame;
        for (std::uint32_t v = 0; v < 2; ++v) {
            FrameGenEngineMotionView view;
            view.view = v;
            view.source = FrameGenMotionSource::kSpaceWarpFb;
            view.vectors = {vectors, {{0, 0}, {960, 960}}, v};
            view.depth = source.depth.subImage;
            view.depth_is_khr = true;
            view.color = source.views[v].subImage;
            view.depth_encoding = {source.depth.minDepth, source.depth.maxDepth, source.depth.nearZ, source.depth.farZ};
            const XrPosef& pose = source.views[v].pose;
            view.game.orientation = {pose.orientation.x, pose.orientation.y, pose.orientation.z, pose.orientation.w};
            view.game.position = {pose.position.x, pose.position.y, pose.position.z};
            record.views.push_back(view);
        }
        record.complete = true;
        target.NoteEngineMotion(record);
        target.CaptureEngineMotion();
    };
    std::uint64_t frames = 0;
    app.before_end = [&](XrTime time) { note(presenter, app, time, ++frames); };
    const auto run = [&](int count) {
        const int executes = gpu.executes;
        for (int i = 0; gpu.executes < executes + count && i < 400; ++i) app.Frame();
        Check(gpu.executes >= executes + count, "engine assist: frames are analysed");
    };
    run(6);
    Check(gpu.tuning.engine_mode == FrameGenEngineMode::kAssist && gpu.tuning.hardware_level && gpu.tuning.engine_filter &&
              !gpu.tuning.engine_cockpit && !gpu.tuning.engine_tint,
          "engine assist: at kAssist, the flow at the hardware's level, the filters' label rules on");
    reload("observe", "", "1");
    run(2);
    Check(gpu.tuning.engine_mode == FrameGenEngineMode::kObserve && gpu.tuning.hardware_level && !gpu.tuning.engine_filter &&
              gpu.tuning.engine_tint,
          "engine assist: a reload to observe takes it from the next frame, the level kept, the switches read again");
    reload("capture", "", "");
    run(2);
    Check(gpu.tuning.engine_mode == FrameGenEngineMode::kObserve && !gpu.tuning.engine_tint,
          "engine assist: a reload to capture waits for the next session");
    reload("assist", "1", "");
    run(2);
    Check(gpu.tuning.engine_mode == FrameGenEngineMode::kAssist && gpu.tuning.engine_filter,
          "engine assist: and back to assist");
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, "engine assist: calls stayed ordered");

    // A session started below Observe never switches to it at a reload.
    FrameGenPresenter census;
    GpuLog census_gpu;
    census_gpu.engine = census_gpu.threaded = census_gpu.jit = true;
    _putenv_s("VECTORXR_FRAMEGEN_ENGINE_MV", "capture");
    StartPresenter(census, census_gpu, FrameGenSynthesisMode::kExtrapolate);
    _putenv_s("VECTORXR_FRAMEGEN_ENGINE_MV", "assist");
    census.Configure(settings);
    _putenv_s("VECTORXR_FRAMEGEN_ENGINE_MV", "");
    Runtime census_runtime;
    census_runtime.paced = true;
    App census_app(census, census_runtime);
    for (int i = 0; census_gpu.executes < 3 && i < 400; ++i) census_app.Frame();
    Check(census_gpu.executes >= 3 && census_gpu.tuning.engine_mode <= FrameGenEngineMode::kCapture,
          "engine assist: a session started at capture stays below observe");
    census.Stop();

    // A backend that cannot read the vectors (Direct3D 11, Vulkan) keeps the
    // flow at its quality's level, the game sending them or not: only frames
    // the vectors may serve end at the hardware's.
    FrameGenPresenter plain;
    GpuLog plain_gpu;
    plain_gpu.depth = plain_gpu.threaded = plain_gpu.jit = true;
    _putenv_s("VECTORXR_FRAMEGEN_ENGINE_MV", "assist");
    StartPresenter(plain, plain_gpu, FrameGenSynthesisMode::kExtrapolate);
    plain.Configure(settings);
    _putenv_s("VECTORXR_FRAMEGEN_ENGINE_MV", "");
    Runtime plain_runtime;
    plain_runtime.paced = true;
    App plain_app(plain, plain_runtime);
    std::uint64_t plain_frames = 0;
    plain_app.before_end = [&](XrTime time) { note(plain, plain_app, time, ++plain_frames); };
    for (int i = 0; plain_gpu.executes < 4 && i < 400; ++i) plain_app.Frame();
    Check(plain_gpu.executes >= 4 && plain_frames > 0 && !plain_gpu.tuning.hardware_level,
          "engine assist: a backend that cannot read the vectors keeps the flow at its quality's level");
    plain.Stop();
}

// Engine motion vectors, stage 6 (VECTORXR_FRAMEGEN_ENGINE_MV=lead): a
// session in Lead runs at kAssist until 30 verdicts in a row let the vectors
// be used as Lead judges them (verdicts only Assist's test lets through do
// not), then at kLead; more than 10% of the last 30 held back hold it at
// kAssist for 300 real frames, then it leads again. The flow ends at the
// hardware's level where the hardware is chosen, the research switches
// (VECTORXR_FRAMEGEN_ENGINE_PREDICATE, _INTERPOLATE) go into the tuning, and
// a config reload goes into Lead only in a session started at Assist or Lead.
void TestEngineMotionLead() {
    const XrSwapchain depth_chain = reinterpret_cast<XrSwapchain>(0x21);
    const XrSwapchain vectors = reinterpret_cast<XrSwapchain>(0x31);
    FrameGenResolvedSettings settings;
    settings.enabled = true;
    settings.synthesis_mode = FrameGenSynthesisMode::kExtrapolate;
    settings.multiplier = FrameGenMultiplier::k2;
    settings.motion_estimation = FrameGenMotionEstimation::kHardware;
    struct Session {
        FrameGenPresenter presenter;
        GpuLog gpu;
        Runtime runtime;
        std::unique_ptr<App> app;
        std::uint64_t frames{0};
    };
    // A session started at `mode`, its frames carrying their vectors' records
    // (with the poses the game rendered with), as the layer hands them over.
    auto start = [&](Session& session, const char* mode, const char* predicate, const char* interpolate) {
        session.gpu.depth = session.gpu.engine = session.gpu.threaded = session.gpu.jit = true;
        session.runtime.paced = true;
        _putenv_s("VECTORXR_FRAMEGEN_ENGINE_MV", mode);
        _putenv_s("VECTORXR_FRAMEGEN_ENGINE_PREDICATE", predicate);
        _putenv_s("VECTORXR_FRAMEGEN_ENGINE_INTERPOLATE", interpolate);
        StartPresenter(session.presenter, session.gpu, FrameGenSynthesisMode::kExtrapolate);
        session.presenter.Configure(settings);
        _putenv_s("VECTORXR_FRAMEGEN_ENGINE_MV", "");
        _putenv_s("VECTORXR_FRAMEGEN_ENGINE_PREDICATE", "");
        _putenv_s("VECTORXR_FRAMEGEN_ENGINE_INTERPOLATE", "");
        session.presenter.TrackSwapchain(depth_chain, 20, 1,
                                         XR_SWAPCHAIN_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT);
        session.presenter.TrackSwapchain(vectors, kFloatFormat, 1,
                                         XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT);
        session.app = std::make_unique<App>(session.presenter, session.runtime);
        App& app = *session.app;
        app.depth.subImage.swapchain = depth_chain;
        app.depth.subImage.imageRect = {{0, 0}, {1200, 1200}};
        app.depth.maxDepth = 1.0f;
        app.depth.nearZ = 0.1f;
        app.depth.farZ = 1000.0f;
        app.before_end = [&session, vectors](XrTime time) {
            const App& source = *session.app;
            FrameGenEngineMotionFrame record;
            record.display_time = time;
            record.projection_frame = ++session.frames;
            for (std::uint32_t v = 0; v < 2; ++v) {
                FrameGenEngineMotionView view;
                view.view = v;
                view.source = FrameGenMotionSource::kSpaceWarpFb;
                view.vectors = {vectors, {{0, 0}, {960, 960}}, v};
                view.depth = source.depth.subImage;
                view.depth_is_khr = true;
                view.color = source.views[v].subImage;
                view.depth_encoding = {source.depth.minDepth, source.depth.maxDepth, source.depth.nearZ, source.depth.farZ};
                const XrPosef& pose = source.views[v].pose;
                view.game.orientation = {pose.orientation.x, pose.orientation.y, pose.orientation.z, pose.orientation.w};
                view.game.position = {pose.position.x, pose.position.y, pose.position.z};
                record.views.push_back(view);
            }
            record.complete = true;
            session.presenter.NoteEngineMotion(record);
            session.presenter.CaptureEngineMotion();
        };
    };
    // Frames until `count` more were analysed, or `until` holds.
    auto run = [](Session& session, int count, const std::function<bool()>& until = {}) {
        const int executes = session.gpu.executes;
        for (int i = 0; session.gpu.executes < executes + count && !(until && until()) && i < 4 * count + 40; ++i) {
            session.app->Frame();
        }
        return session.gpu.executes - executes;
    };
    auto mode = [](Session& session) { return session.gpu.tuning.engine_mode; };

    {
        Session session;
        start(session, "lead", "0", "lead");
        // The swapchains made at the start settle for 3 s (G8): no evidence,
        // so no verdicts, yet: at Assist.
        run(session, 4);
        Check(mode(session) == FrameGenEngineMode::kAssist && session.gpu.tuning.hardware_level &&
                  !session.gpu.tuning.engine_predicate && session.gpu.tuning.engine_interpolate,
              "engine lead: at kAssist before any verdict, the hardware's level, the research switches in the tuning");
        std::this_thread::sleep_for(std::chrono::milliseconds(3100));
        // Verdicts letting Assist use the vectors but not Lead (its own
        // photometric test, against no motion): no Lead.
        session.gpu.lead_verdicts_held = true;
        run(session, 200, [&] { return session.gpu.verdict_frames >= 60; });
        Check(session.gpu.verdict_frames >= 60 && session.gpu.verdicts_held_back == 0 &&
                  mode(session) == FrameGenEngineMode::kAssist,
              "engine lead: led on verdicts only Assist's test let through");
        session.gpu.lead_verdicts_held = false;
        const std::uint64_t judged = session.gpu.verdict_frames;
        // 30 verdicts in a row letting the vectors be used: Lead.
        run(session, 200, [&] { return session.gpu.verdict_frames >= judged + 25; });
        Check(session.gpu.verdict_frames >= judged + 25 && mode(session) == FrameGenEngineMode::kAssist,
              "engine lead: at kAssist before 30 verdicts in a row");
        run(session, 40, [&] { return mode(session) == FrameGenEngineMode::kLead; });
        const std::uint64_t entered = session.gpu.verdict_frames - judged;
        Check(mode(session) == FrameGenEngineMode::kLead && entered >= 30 && entered <= 34,
              "engine lead: kLead after 30 verdicts in a row (" + std::to_string(entered) + " judged)");
        // Verdicts holding the vectors back: a fourth in the last 30 holds
        // them at Assist.
        session.gpu.verdicts_held = true;
        run(session, 40, [&] { return mode(session) == FrameGenEngineMode::kAssist; });
        const std::uint64_t held = session.gpu.verdicts_held_back;
        Check(mode(session) == FrameGenEngineMode::kAssist && held >= 4 && held <= 7,
              "engine lead: held at kAssist after 4 verdicts held back (" + std::to_string(held) + ")");
        // Held there for 300 real frames, though the verdicts let the vectors
        // be used again at once.
        session.gpu.verdicts_held = false;
        const int assisted = run(session, 400, [&] { return mode(session) == FrameGenEngineMode::kLead; });
        Check(mode(session) == FrameGenEngineMode::kLead && assisted >= 300 && assisted <= 306,
              "engine lead: kLead again after 300 frames at kAssist (" + std::to_string(assisted) + ")");
        // Held at Assist again, its verdicts there letting Assist use the
        // vectors but not Lead: still at kAssist past the 300 frames, then
        // Lead after 30 that let Lead use them.
        session.gpu.verdicts_held = true;
        run(session, 40, [&] { return mode(session) == FrameGenEngineMode::kAssist; });
        session.gpu.verdicts_held = false;
        session.gpu.lead_verdicts_held = true;
        const std::uint64_t held_twice = session.gpu.verdicts_held_back;
        run(session, 340);
        Check(mode(session) == FrameGenEngineMode::kAssist && session.gpu.verdicts_held_back <= held_twice + 1,
              "engine lead: led again after the 300 frames on verdicts only Assist's test let through");
        session.gpu.lead_verdicts_held = false;
        const std::uint64_t judged_again = session.gpu.verdict_frames;
        run(session, 60, [&] { return mode(session) == FrameGenEngineMode::kLead; });
        const std::uint64_t reentered = session.gpu.verdict_frames - judged_again;
        Check(mode(session) == FrameGenEngineMode::kLead && reentered >= 30 && reentered <= 34,
              "engine lead: kLead after 30 verdicts in a row that let Lead use the vectors (" + std::to_string(reentered) +
                  " judged)");
        // A reload to Assist and back: Lead once 30 verdicts in a row came.
        auto reload = [&](const char* to) {
            _putenv_s("VECTORXR_FRAMEGEN_ENGINE_MV", to);
            session.presenter.Configure(settings);
            _putenv_s("VECTORXR_FRAMEGEN_ENGINE_MV", "");
        };
        reload("assist");
        run(session, 3);
        Check(mode(session) == FrameGenEngineMode::kAssist, "engine lead: a reload to assist");
        reload("lead");
        run(session, 3);
        Check(mode(session) == FrameGenEngineMode::kAssist, "engine lead: a reload into lead starts at kAssist");
        run(session, 60, [&] { return mode(session) == FrameGenEngineMode::kLead; });
        Check(mode(session) == FrameGenEngineMode::kLead, "engine lead: and leads after 30 verdicts in a row");
        session.presenter.Stop();
        Check(!session.runtime.ordering_violation && !g_release_violation, "engine lead: calls stayed ordered");
    }

    // A session started at Observe never leads at a reload (its flow's level
    // was set by the mode it started in); the switches' defaults.
    {
        Session session;
        start(session, "observe", "", "");
        run(session, 2);
        _putenv_s("VECTORXR_FRAMEGEN_ENGINE_MV", "lead");
        session.presenter.Configure(settings);
        _putenv_s("VECTORXR_FRAMEGEN_ENGINE_MV", "");
        run(session, 3);
        Check(mode(session) == FrameGenEngineMode::kObserve && !session.gpu.tuning.hardware_level &&
                  session.gpu.tuning.engine_predicate && !session.gpu.tuning.engine_interpolate,
              "engine lead: a session started at observe does not lead at a reload");
        session.presenter.Stop();
    }
}

// Engine motion vectors, stage 7 (VECTORXR_FRAMEGEN_ENGINE_MAP=merged,
// _MAP_REUSE=1, _REACH=1.5, read at Start): the switches go into the tuning;
// while the next real frame is late, a real frame whose analysis merged the
// vectors into every view with its depth is moved past one interval up to the
// reach (seen from where the eye will be then), one whose analysis did not,
// or left one eye without depth (no engine motion map there: the eyes would
// part), one interval at most.
void TestEngineMap() {
    const XrSwapchain depth_chain = reinterpret_cast<XrSwapchain>(0x21);
    const XrSwapchain vectors = reinterpret_cast<XrSwapchain>(0x31);
    FrameGenResolvedSettings settings;
    settings.enabled = true;
    settings.synthesis_mode = FrameGenSynthesisMode::kExtrapolate;
    settings.multiplier = FrameGenMultiplier::k2;
    for (int variant = 0; variant < 3; ++variant) {
        const bool merged = variant != 1;
        const bool one_eye = variant == 2;
        const std::string name = variant == 0 ? "engine map" : merged ? "engine map, one eye without depth" : "engine map, not merged";
        FrameGenPresenter presenter;
        GpuLog gpu;
        Runtime runtime;
        gpu.depth = gpu.engine = gpu.threaded = gpu.jit = true;
        gpu.merged = merged;
        gpu.depthless_view = one_eye ? 1 : -1;
        runtime.paced = true;
        _putenv_s("VECTORXR_FRAMEGEN_ENGINE_MV", "assist");
        _putenv_s("VECTORXR_FRAMEGEN_ENGINE_MAP", "merged");
        _putenv_s("VECTORXR_FRAMEGEN_ENGINE_MAP_REUSE", "1");
        _putenv_s("VECTORXR_FRAMEGEN_ENGINE_REACH", "1.5");
        StartPresenter(presenter, gpu, FrameGenSynthesisMode::kExtrapolate);
        presenter.Configure(settings);
        for (const char* name_of : {"VECTORXR_FRAMEGEN_ENGINE_MV", "VECTORXR_FRAMEGEN_ENGINE_MAP",
                                    "VECTORXR_FRAMEGEN_ENGINE_MAP_REUSE", "VECTORXR_FRAMEGEN_ENGINE_REACH"}) {
            _putenv_s(name_of, "");
        }
        presenter.TrackSwapchain(depth_chain, 20, 1, XR_SWAPCHAIN_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT);
        presenter.TrackSwapchain(vectors, kFloatFormat, 1, XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT);
        App app(presenter, runtime);
        app.eye_speed = 0.5;
        app.depth.subImage.swapchain = depth_chain;
        app.depth.subImage.imageRect = {{0, 0}, {1200, 1200}};
        app.depth.maxDepth = 1.0f;
        app.depth.nearZ = 0.1f;
        app.depth.farZ = 1000.0f;
        std::uint64_t frames = 0;
        app.before_end = [&](XrTime time) {
            FrameGenEngineMotionFrame record;
            record.display_time = time;
            record.projection_frame = ++frames;
            for (std::uint32_t v = 0; v < 2; ++v) {
                FrameGenEngineMotionView view;
                view.view = v;
                view.source = FrameGenMotionSource::kSpaceWarpFb;
                view.vectors = {vectors, {{0, 0}, {960, 960}}, v};
                view.depth = app.depth.subImage;
                view.depth_is_khr = true;
                view.color = app.views[v].subImage;
                view.depth_encoding = {app.depth.minDepth, app.depth.maxDepth, app.depth.nearZ, app.depth.farZ};
                const XrPosef& pose = app.views[v].pose;
                view.game.orientation = {pose.orientation.x, pose.orientation.y, pose.orientation.z, pose.orientation.w};
                view.game.position = {pose.position.x, pose.position.y, pose.position.z};
                record.views.push_back(view);
            }
            record.complete = true;
            presenter.NoteEngineMotion(record);
            presenter.CaptureEngineMotion();
        };
        for (int i = 0; gpu.executes < 4 && i < 60; ++i) app.Frame();
        Check(gpu.tuning.engine_map == FrameGenEngineMap::kMerged && gpu.tuning.engine_map_reuse &&
                  gpu.tuning.engine_reach == 1.5f,
              name + ": the switches in the tuning");
        // The swapchains made at the start settle for 3 s (G8); then frames
        // whose vectors are merged in.
        std::this_thread::sleep_for(std::chrono::milliseconds(3100));
        const std::uint64_t judged = gpu.verdict_frames;
        for (int i = 0; gpu.verdict_frames < judged + 10 && i < 100; ++i) app.Frame();
        Check(gpu.verdict_frames >= judged + 10, name + ": frames judged");
        // The next real frame three intervals late (six refreshes at 2x).
        std::size_t before = 0;
        {
            std::scoped_lock lock(gpu.syntheses_mutex);
            before = gpu.syntheses.size();
        }
        SleepPrecise(std::chrono::steady_clock::now() + std::chrono::nanoseconds(6 * kPeriod));
        for (int i = 0; i < 4; ++i) app.Frame();
        float farthest = 0.0f;
        int past = 0;
        {
            std::scoped_lock lock(gpu.syntheses_mutex);
            for (std::size_t i = before; i < gpu.syntheses.size(); ++i) {
                const GpuLog::Synthesis& entry = gpu.syntheses[i];
                if (entry.mode != FrameGenSynthesisMode::kExtrapolate) continue;
                farthest = std::max(farthest, entry.fraction);
                past += entry.fraction > 1.0f ? 1 : 0;
            }
        }
        Check(merged && !one_eye ? past > 0 && farthest <= 1.5f : farthest <= 1.0f,
              name + ": moved past one interval " + std::to_string(past) + " times, up to " + std::to_string(farthest));
        presenter.Stop();
        Check(!runtime.ordering_violation && !g_release_violation, name + ": calls stayed ordered");
    }
}

// Engine motion vectors, stage 8 (VECTORXR_FRAMEGEN_ENGINE_VISIBILITY=1 or
// =merge, _BIDIR=1, read at Start): the switches go into the tuning; other
// values, or none, leave them off.
void TestEngineVisibility() {
    struct Variant {
        const char* visibility;
        const char* bidir;
        bool seen;
        bool synthesis;
        bool forward;
    };
    for (const Variant& variant : {Variant{"1", "", true, true, false}, Variant{"merge", "1", true, false, true},
                                   Variant{"2", "0", false, false, false}, Variant{"", "", false, false, false}}) {
        const std::string name = std::string("engine visibility (") + variant.visibility + ", " + variant.bidir + ")";
        FrameGenPresenter presenter;
        GpuLog gpu;
        Runtime runtime;
        gpu.depth = gpu.engine = gpu.threaded = gpu.jit = true;
        runtime.paced = true;
        _putenv_s("VECTORXR_FRAMEGEN_ENGINE_MV", "assist");
        _putenv_s("VECTORXR_FRAMEGEN_ENGINE_VISIBILITY", variant.visibility);
        _putenv_s("VECTORXR_FRAMEGEN_ENGINE_BIDIR", variant.bidir);
        StartPresenter(presenter, gpu, FrameGenSynthesisMode::kInterpolate);
        for (const char* name_of :
             {"VECTORXR_FRAMEGEN_ENGINE_MV", "VECTORXR_FRAMEGEN_ENGINE_VISIBILITY", "VECTORXR_FRAMEGEN_ENGINE_BIDIR"}) {
            _putenv_s(name_of, "");
        }
        App app(presenter, runtime);
        for (int i = 0; gpu.executes < 3 && i < 40; ++i) app.Frame();
        Check(gpu.executes >= 3 && gpu.tuning.engine_visibility == variant.seen &&
                  gpu.tuning.engine_visibility_synthesis == variant.synthesis && gpu.tuning.engine_bidir == variant.forward,
              name + ": the switches in the tuning");
        presenter.Stop();
        Check(!runtime.ordering_violation && !g_release_violation, name + ": calls stayed ordered");
    }
}

// Engine motion vectors, stage 3 (VECTORXR_FRAMEGEN_ENGINE_MV=observe): once
// the game's swapchains settled, each frame analysed just in time whose
// vectors no gate holds back asks for their evidence
// (FrameGenViewRequest::engine_motion) with the poses the game rendered it
// and the frame before with; where the head's turn changed by 2 degrees a
// frame and both frames may calibrate, with the frame before that's too
// (engine_lag). Pivot's change moving keeps a frame from calibrating, not
// from its evidence; a gate (FRAME_SKIP) keeps it from both. The backend runs
// at kObserve, the flow at its quality's level (the hardware's level is
// Assist's).
void TestEngineMotionObserve() {
    const XrSwapchain depth_chain = reinterpret_cast<XrSwapchain>(0x21);
    const XrSwapchain vectors = reinterpret_cast<XrSwapchain>(0x31);
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    gpu.depth = gpu.engine = gpu.threaded = gpu.jit = true;
    runtime.paced = true;
    _putenv_s("VECTORXR_FRAMEGEN_ENGINE_MV", "observe");
    StartPresenter(presenter, gpu, FrameGenSynthesisMode::kExtrapolate);
    _putenv_s("VECTORXR_FRAMEGEN_ENGINE_MV", "");
    presenter.TrackSwapchain(depth_chain, 20, 1, XR_SWAPCHAIN_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT);
    presenter.TrackSwapchain(vectors, kFloatFormat, 1, XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT);
    App app(presenter, runtime);
    app.depth.subImage.swapchain = depth_chain;
    app.depth.subImage.imageRect = {{0, 0}, {1200, 1200}};
    app.depth.maxDepth = 1.0f;
    app.depth.nearZ = 0.1f;
    app.depth.farZ = 1000.0f;
    std::uint64_t frames = 0;
    float pivot_x = 0.0f; // Pivot's change: the game rendered this far left of the pose declared
    bool skip = false;    // the game marks its frames FRAME_SKIP
    bool one_view = false; // the right view alone carries a structure
    // As the layer: the frame's record, with the poses the game rendered
    // with, then its capture.
    app.before_end = [&](XrTime time) {
        FrameGenEngineMotionFrame record;
        record.display_time = time;
        record.projection_frame = ++frames;
        for (std::uint32_t v = one_view ? 1 : 0; v < 2; ++v) {
            FrameGenEngineMotionView view;
            view.view = v;
            view.source = FrameGenMotionSource::kSpaceWarpFb;
            view.vectors = {vectors, {{0, 0}, {960, 960}}, v};
            view.depth = app.depth.subImage;
            view.depth_is_khr = true;
            view.color = app.views[v].subImage;
            view.depth_encoding = {app.depth.minDepth, app.depth.maxDepth, app.depth.nearZ, app.depth.farZ};
            view.frame_skip = skip;
            const XrPosef& pose = app.views[v].pose;
            view.game.orientation = {pose.orientation.x, pose.orientation.y, pose.orientation.z, pose.orientation.w};
            view.game.position = {pose.position.x - pivot_x, pose.position.y, pose.position.z};
            record.views.push_back(view);
        }
        record.complete = !one_view;
        presenter.NoteEngineMotion(record);
        presenter.CaptureEngineMotion();
    };
    // Frames until `count` more were analysed.
    const auto run = [&](int count) {
        const int executes = gpu.executes;
        for (int i = 0; gpu.executes < executes + count && i < 400; ++i) app.Frame();
        Check(gpu.executes >= executes + count, "engine observe: frames are analysed");
    };
    const auto asked = [&] {
        return gpu.last.size() == 2 && gpu.last[0].request.engine_motion && gpu.last[1].request.engine_motion;
    };
    const auto calibrating = [&] {
        return gpu.last.size() == 2 && gpu.last[0].request.engine_calibrate && gpu.last[1].request.engine_calibrate;
    };

    // The swapchains made at the start settle for 3 s (G8): no evidence yet.
    run(6);
    Check(gpu.tuning.engine_mode == FrameGenEngineMode::kObserve && gpu.tuning.analyze_only && !gpu.tuning.hardware_level &&
              !asked(),
          "engine observe: just in time at kObserve, no evidence while the swapchains settle");
    std::this_thread::sleep_for(std::chrono::milliseconds(3100));
    run(4);
    Check(asked() && calibrating() && !gpu.last[0].request.engine_lag,
          "engine observe: settled and paired, the frame's vectors' evidence is asked for");
    const FrameGenViewRequest& steady = gpu.last[1].request;
    Check(steady.game_newest.position == steady.newest.position &&
              steady.game_newest.orientation == steady.newest.orientation &&
              steady.game_previous.position == steady.previous.position,
          "engine observe: with the game's poses (Pivot's change none)");

    // The head turning 2.5 degrees one way, then back, frame by frame: the
    // turn changes by 5 degrees a frame, so the pair before is asked for.
    const float half = 2.5f * 3.14159265f / 360.0f;
    for (XrCompositionLayerProjectionView& view : app.views) view.pose.orientation = {0.0f, std::sin(half), 0.0f, std::cos(half)};
    run(1);
    bool lagged = false;
    for (int i = 0; i < 6; ++i) {
        for (XrCompositionLayerProjectionView& view : app.views) {
            view.pose.orientation = view.pose.orientation.y != 0.0f ? XrQuaternionf{0.0f, 0.0f, 0.0f, 1.0f}
                                                                    : XrQuaternionf{0.0f, std::sin(half), 0.0f, std::cos(half)};
        }
        run(1);
        const FrameGenViewRequest& request = gpu.last[0].request;
        lagged = lagged || (request.engine_lag && request.game_before.orientation == request.game_newest.orientation &&
                            request.game_previous.orientation != request.game_newest.orientation);
    }
    Check(lagged, "engine observe: a turn changing by 5 degrees a frame asks for the pair before");
    for (XrCompositionLayerProjectionView& view : app.views) view.pose.orientation = {0.0f, 0.0f, 0.0f, 1.0f};
    run(3);
    Check(asked() && !gpu.last[0].request.engine_lag, "engine observe: a steady head asks for no pair before");

    // Pivot's change moving: evidence, no calibration, the game's poses as
    // rendered (the declared ones less the change).
    bool moving = true;
    for (int i = 0; i < 4; ++i) {
        pivot_x += 0.002f;
        run(1);
        moving = moving && asked() && !calibrating() &&
                 std::abs(gpu.last[0].request.game_newest.position[0] - (gpu.last[0].request.newest.position[0] - pivot_x)) < 1e-6f;
    }
    Check(moving, "engine observe: Pivot's change moving still asks for evidence, never calibrates");

    // FRAME_SKIP: a gate, so no evidence.
    skip = true;
    run(3);
    Check(!asked(), "engine observe: a frame a gate holds back asks for no evidence");
    skip = false;
    run(3);
    Check(asked(), "engine observe: asked again once no gate holds the frames back");

    // One eye's vectors alone (Star Citizen fills one eye's depth only), by
    // the record (one view's structure) or by the views' newest censuses
    // (one view's vectors exactly zero everywhere in its region, the
    // other's not): neither eye's evidence is asked for.
    one_view = true;
    run(3);
    Check(!asked() && gpu.last.size() == 2 && !gpu.last[1].request.engine_motion,
          "engine observe: one eye's structure alone asks for neither eye's evidence");
    one_view = false;
    run(3);
    Check(asked(), "engine observe: asked again with both eyes' structures");
    std::uint64_t sequence = 0;
    // A view's census: its region's statistics grid finite throughout, the
    // longest vector there `longest`; the hash grid, over the whole image,
    // `zeros` exact zeros.
    const auto census = [&](std::size_t view, float longest, std::uint32_t zeros) {
        FrameGenEngineCensus taken;
        taken.sequence = ++sequence;
        taken.frame = frames;
        taken.view = view;
        taken.images = 3;
        taken.censused = 1u << 1; // the image the vectors are thought to be in alone
        taken.image[1].finite = kFrameGenEngineStatsTexels;
        taken.image[1].max_abs = longest;
        taken.image[1].zeros = zeros;
        taken.image[0].finite = kFrameGenEngineStatsTexels; // never read
        std::scoped_lock lock(gpu.motion_mutex);
        gpu.census.push_back(taken);
    };
    census(0, 0.0f, kFrameGenEngineHashTexels);
    census(1, 0.25f, 120);
    run(3);
    Check(!asked(), "engine observe: one eye's vectors zero everywhere the census reads asks for neither eye's evidence");
    census(0, 0.5f, 300);
    run(3);
    Check(asked(), "engine observe: asked again once both eyes' censuses find vectors");
    // Both views side by side in one slice: the hash grid, over the whole
    // image, finds the same zeros for both; the region says.
    census(0, 0.5f, 2048);
    census(1, 0.0f, 2048);
    run(3);
    Check(!asked(), "engine observe: one eye's half of a shared slice zero asks for neither eye's evidence");
    census(1, 0.25f, 2048);
    run(3);
    Check(asked(), "engine observe: asked again once both halves hold vectors");
    census(0, 0.0f, kFrameGenEngineHashTexels);
    census(1, 0.0f, kFrameGenEngineHashTexels);
    run(3);
    Check(asked(), "engine observe: both eyes' vectors zero everywhere (nothing moved) is no one-eye frame");
    Check(!gpu.prior, "engine observe: no prior for XR_FB_space_warp from an unknown Direct3D game");
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, "engine observe: calls stayed ordered");
}

// Engine motion vectors, stage 4: whatever VECTORXR_FRAMEGEN_ENGINE_MV says
// (off here), each frame paired with the frame before's record carries the
// application's movement (FrameGenViewRequest::app_delta) with the poses the
// game rendered both frames with; not where the views' deltas differ, at
// FRAME_SKIP or at a camera cut. Nothing waits for the swapchains to settle:
// the movement is the frame's whatever its vectors are.
void TestEngineDelta() {
    const XrSwapchain depth_chain = reinterpret_cast<XrSwapchain>(0x21);
    const XrSwapchain vectors = reinterpret_cast<XrSwapchain>(0x31);
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    gpu.depth = gpu.threaded = gpu.jit = true;
    runtime.paced = true;
    StartPresenter(presenter, gpu, FrameGenSynthesisMode::kExtrapolate);
    presenter.TrackSwapchain(depth_chain, 20, 1, XR_SWAPCHAIN_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT);
    presenter.TrackSwapchain(vectors, kFloatFormat, 1, XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT);
    App app(presenter, runtime);
    app.depth.subImage.swapchain = depth_chain;
    app.depth.subImage.imageRect = {{0, 0}, {1200, 1200}};
    app.depth.maxDepth = 1.0f;
    app.depth.nearZ = 0.1f;
    app.depth.farZ = 1000.0f;
    std::uint64_t frames = 0;
    float forward = 1.8f;      // the application's movement a frame
    float other_forward = 1.8f; // ... as view 1's structure has it
    bool skip = false;
    app.before_end = [&](XrTime time) {
        FrameGenEngineMotionFrame record;
        record.display_time = time;
        record.projection_frame = ++frames;
        for (std::uint32_t v = 0; v < 2; ++v) {
            FrameGenEngineMotionView view;
            view.view = v;
            view.source = FrameGenMotionSource::kSpaceWarpFb;
            view.vectors = {vectors, {{0, 0}, {960, 960}}, v};
            view.depth = app.depth.subImage;
            view.depth_is_khr = true;
            view.color = app.views[v].subImage;
            view.depth_encoding = {app.depth.minDepth, app.depth.maxDepth, app.depth.nearZ, app.depth.farZ};
            view.frame_skip = skip;
            view.app_delta.position.z = v ? other_forward : forward;
            const XrPosef& pose = app.views[v].pose;
            view.game.orientation = {pose.orientation.x, pose.orientation.y, pose.orientation.z, pose.orientation.w};
            // The game rendered 1 cm right of the declared pose (Pivot).
            view.game.position = {pose.position.x + 0.01f, pose.position.y, pose.position.z};
            record.views.push_back(view);
        }
        record.complete = true;
        presenter.NoteEngineMotion(record);
    };
    const auto run = [&](int count) {
        const int executes = gpu.executes;
        for (int i = 0; gpu.executes < executes + count && i < 400; ++i) app.Frame();
        Check(gpu.executes >= executes + count, "engine delta: frames are analysed");
    };
    const auto carried = [&] {
        return gpu.last.size() == 2 && gpu.last[0].request.app_delta && gpu.last[1].request.app_delta;
    };

    run(4);
    const FrameGenViewRequest& request = gpu.last[1].request;
    Check(carried() && request.delta_position[2] == 1.8f && request.delta_orientation[3] == 1.0f &&
              request.game_newest.position[0] == request.newest.position[0] + 0.01f &&
              request.game_previous.position[0] == request.previous.position[0] + 0.01f && !request.engine_motion,
          "engine delta: paired frames carry the movement and the game's poses, engine motion off");
    // The views' structures disagree: the frame's movement is not known.
    other_forward = 2.0f;
    run(2);
    Check(!gpu.last[0].request.app_delta && !gpu.last[1].request.app_delta, "engine delta: none where the views differ");
    other_forward = forward;
    run(2);
    Check(carried(), "engine delta: carried again once they agree");
    // FRAME_SKIP: the frame repeats the one before.
    skip = true;
    run(2);
    Check(!carried(), "engine delta: none at FRAME_SKIP");
    skip = false;
    run(2);
    Check(carried(), "engine delta: carried again after FRAME_SKIP");
    // A camera cut (100 m in a frame), and the frame after (its pair).
    forward = other_forward = 100.0f;
    run(1);
    Check(!carried(), "engine delta: none at a camera cut");
    forward = other_forward = 1.8f;
    run(3);
    Check(carried(), "engine delta: carried again after the cut");
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, "engine delta: calls stayed ordered");
}

void TestOverlappingWaitIsHeld() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    StartPresenter(presenter, gpu, FrameGenSynthesisMode::kInterpolate);
    App app(presenter, runtime);
    for (int i = 0; i < 4; ++i) app.Frame();
    // DCS-style threading: the next wait arrives while the previous frame is
    // inside its end, which itself waits on the runtime for longer than the
    // hold. A claimed frame is waited for, never demoted.
    runtime.wait_sleep_ms = 320;
    const XrFrameState state = app.Wait();
    app.Begin();
    app.Release();
    std::thread ender([&] { Check(XR_SUCCEEDED(app.End(state.predictedDisplayTime)), "overlapped end"); });
    std::this_thread::sleep_for(20ms);
    App other(presenter, runtime);
    const XrFrameState next = other.Wait();
    ender.join();
    runtime.wait_sleep_ms = 0;
    other.Begin();
    other.Release();
    Check(XR_SUCCEEDED(other.End(next.predictedDisplayTime)), "follow-up end");
    Check(!runtime.ordering_violation, "an early wait never reached the runtime mid-pair");
    Check(presenter.Status().state != FrameGenState::kPaused && presenter.Status().demoted == 0,
          "a slow claimed frame neither pauses nor demotes");
}

void TestUnclaimedFrameIsDemoted() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    StartPresenter(presenter, gpu, FrameGenSynthesisMode::kInterpolate);
    App app(presenter, runtime);
    for (int i = 0; i < 4; ++i) app.Frame();
    // Another thread waits while this engaged frame is still rendering (a
    // hitch longer than the hold): the frame is demoted to one submission.
    const XrFrameState stalled = app.Wait();
    app.Begin();
    std::atomic<bool> waited{false};
    XrFrameState next{};
    App other(presenter, runtime);
    std::thread waiter([&] {
        next = other.Wait();
        waited = true;
    });
    std::this_thread::sleep_for(400ms);
    Check(waited.load(), "a wait held behind an unclaimed frame is released after the hold");
    const std::size_t before = runtime.Submissions();
    app.Release();
    Check(XR_SUCCEEDED(app.End(stalled.predictedDisplayTime)), "demoted frame end");
    Check(runtime.Submissions() == before + 1, "a demoted frame submits once");
    waiter.join();
    other.Begin();
    other.Release();
    Check(XR_SUCCEEDED(other.End(next.predictedDisplayTime)), "follow-up end");
    Check(!runtime.ordering_violation, "demotion kept runtime calls ordered");
    Check(presenter.Status().demoted == 1, "the demotion is counted");
}

void TestSameThreadDoubleWait() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    StartPresenter(presenter, gpu, FrameGenSynthesisMode::kInterpolate);
    App app(presenter, runtime);
    for (int i = 0; i < 4; ++i) app.Frame();
    // One thread: wait N, begin N, wait N+1, end N. Holding would deadlock
    // until the timeout, so the frame is demoted at once.
    const XrFrameState first = app.Wait();
    app.Begin();
    const auto start = std::chrono::steady_clock::now();
    const XrFrameState second = app.Wait();
    Check(std::chrono::steady_clock::now() - start < 150ms, "a same-thread wait is not held");
    app.Release();
    Check(XR_SUCCEEDED(app.End(first.predictedDisplayTime)), "first end");
    app.Begin();
    app.Release();
    Check(XR_SUCCEEDED(app.End(second.predictedDisplayTime)), "second end");
    Check(!runtime.ordering_violation, "same-thread overlap kept runtime calls ordered");
    // The frame ended after all: a demotion, not an abandoned frame.
    const FrameGenStatus status = presenter.Status();
    Check(status.demoted == 1 && status.abandoned == 0 && runtime.discarded == 0,
          "a frame ended after the next wait is demoted, not abandoned");
}

void TestWaitThreadSeparateFromEndThread() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    StartPresenter(presenter, gpu, FrameGenSynthesisMode::kInterpolate);
    App app(presenter, runtime);
    // The spec allows waiting on one thread while another begins and ends
    // frames, and the waiter may wait for frame N + 1 before frame N ends.
    // That must hold the waiter, not demote the frame.
    std::mutex mutex;
    std::condition_variable cv;
    std::deque<XrFrameState> ready;
    int begun = 0;
    constexpr int kFrames = 24;
    std::thread waiter([&] {
        for (int i = 0; i < kFrames; ++i) {
            {
                // A real runtime blocks the next wait until the previous
                // frame has begun; it may still be rendering.
                std::unique_lock lock(mutex);
                cv.wait(lock, [&] { return begun >= i; });
            }
            const XrFrameState state = app.Wait();
            std::scoped_lock lock(mutex);
            ready.push_back(state);
            cv.notify_all();
        }
    });
    for (int i = 0; i < kFrames; ++i) {
        XrFrameState state{};
        {
            std::unique_lock lock(mutex);
            cv.wait(lock, [&] { return !ready.empty(); });
            state = ready.front();
            ready.pop_front();
        }
        app.Begin();
        {
            std::scoped_lock lock(mutex);
            ++begun;
            cv.notify_all();
        }
        std::this_thread::sleep_for(2ms); // render
        app.Release();
        Check(XR_SUCCEEDED(app.End(state.predictedDisplayTime)), "end on the render thread");
    }
    waiter.join();
    const FrameGenStatus status = presenter.Status();
    Check(status.demoted == 0 && status.state == FrameGenState::kActive && status.generated >= kFrames / 2,
          "a separate wait thread keeps generating without demotions");
    Check(!runtime.ordering_violation && !g_release_violation, "separate wait and end threads kept calls ordered");
}

void TestRefusedCaptureUsage() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    // The runtime refused TRANSFER_SRC, so the swapchains lack the usage the
    // copy needs: generation must not touch them.
    StartPresenter(presenter, gpu, FrameGenSynthesisMode::kInterpolate, kFormat, XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT);
    App app(presenter, runtime);
    for (int i = 0; i < 6; ++i) app.Frame();
    Check(gpu.captures == 0 && gpu.executes == 0, "no copy from a swapchain without the copy usage");
    Check(presenter.Status().state == FrameGenState::kUnavailable, "refused copy usage makes generation unavailable");
    Check(!runtime.ordering_violation, "an unavailable session keeps calls ordered");
}

void TestOutputWaitTimeout() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    StartPresenter(presenter, gpu, FrameGenSynthesisMode::kInterpolate);
    App app(presenter, runtime);
    for (int i = 0; i < 4; ++i) app.Frame();
    const int executes = gpu.executes;
    {
        std::scoped_lock lock(g_xr_mutex);
        g_wait_timeouts = 1;
    }
    app.Frame();
    Check(gpu.executes == executes, "an output that is still in use is not written");
    app.Frame();
    Check(gpu.executes == executes + 1, "the next frame retries the wait and generates");
    Check(!g_release_violation, "an image is never released before its wait succeeded");
    Check(presenter.Status().state == FrameGenState::kActive, "a timeout neither pauses nor disengages");
}

void TestOutputFormatFallback() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    // The app renders FP16, but the runtime only offers 8-bit sRGB outputs.
    StartPresenter(presenter, gpu, FrameGenSynthesisMode::kInterpolate, kFloatFormat);
    App app(presenter, runtime);
    for (int i = 0; i < 6; ++i) app.Frame();
    Check(gpu.executes >= 3 && gpu.last[0].request.output == FrameGenOutputKind::kSrgb8,
          "the sRGB fallback reaches the shader so it encodes");
    Check(g_creates == 2, "fallback outputs are created once, not every frame");
}

void TestFailuresRetryAndToggle() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    StartPresenter(presenter, gpu, FrameGenSynthesisMode::kInterpolate);
    presenter.SetRetryPolicy(0ms, 1);
    App app(presenter, runtime);
    for (int i = 0; i < 5; ++i) app.Frame();

    // GPU failures fall back to repeating the real frame, then pause.
    gpu.fail = true;
    for (int i = 0; i < 3; ++i) app.Frame();
    Check(presenter.Status().state == FrameGenState::kPaused && presenter.Status().retry_pending,
          "repeated GPU failures pause with a retry pending");
    gpu.fail = false;
    // The automatic retry rebuilds the cadence and re-engages.
    for (int i = 0; i < 5; ++i) app.Frame();
    Check(presenter.Status().state == FrameGenState::kActive, "the automatic retry re-engages");

    // A runtime rejection of the generated frame pauses immediately; the
    // single retry is spent, so it stays paused until the toggle.
    runtime.fail_next_submit = true;
    const XrFrameState state = app.Wait();
    app.Begin();
    app.Release();
    Check(app.End(state.predictedDisplayTime) == XR_ERROR_TIME_INVALID, "runtime error reaches the app");
    Check(presenter.Status().state == FrameGenState::kPaused && !presenter.Status().retry_pending,
          "a runtime rejection pauses; retries are bounded");
    for (int i = 0; i < 4; ++i) {
        Check(app.Frame().predictedDisplayPeriod == kPeriod, "a paused session passes through");
    }
    Check(presenter.Toggle() && presenter.Status().state == FrameGenState::kWaiting, "the toggle retries after a pause");
    for (int i = 0; i < 4; ++i) app.Frame();
    Check(presenter.Status().state == FrameGenState::kActive, "re-engaged after the toggle");

    Check(!presenter.Toggle() && presenter.Status().state == FrameGenState::kOff, "toggle off");
    for (int i = 0; i < 6; ++i) {
        Check(app.Frame().predictedDisplayPeriod == kPeriod, "toggled off never engages");
    }
    Check(presenter.OsdText() == "Off" && presenter.CompactOsdText() == "Off", "OSD shows off");
    Check(!runtime.ordering_violation && !g_release_violation, "calls stayed ordered through failures");
}

// OpenComposite without invertUsingShaders flips an image with a negative
// height (EmuVR, issue 107), which OpenXR does not allow: generation pauses
// naming the rectangle instead of making zero-height images, and the game's
// frames still pass through.
void TestFlippedImageRectPauses() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    StartPresenter(presenter, gpu, FrameGenSynthesisMode::kInterpolate);
    presenter.SetRetryPolicy(0ms, 0);
    App app(presenter, runtime);
    for (auto& view : app.views) view.subImage.imageRect = {{0, 1600}, {1600, -1600}};
    for (int i = 0; i < 10; ++i) app.Frame();
    const FrameGenStatus status = presenter.Status();
    Check(gpu.executes == 0, "flipped: nothing is generated");
    Check(status.state == FrameGenState::kPaused && !status.retry_pending, "flipped: generation pauses");
    Check(status.reason.find("1600x-1600 at 0,1600") != std::string::npos &&
              status.reason.find("invertUsingShaders") != std::string::npos,
          "flipped: the pause names the rectangle and the OpenComposite setting");
    Check(IsAppImage(runtime.Snapshot().back().swapchains), "flipped: the game's frame is still shown");
    Check(!runtime.ordering_violation && !g_release_violation, "flipped: calls stayed ordered");
}

// A frame whose images were not captured when the game released them (a
// view's first frame, or its region changed) is skipped, never read after
// release: it is not a GPU failure, so it never pauses generation.
void TestUncapturedFramesAreSkipped() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    StartPresenter(presenter, gpu, FrameGenSynthesisMode::kInterpolate);
    App app(presenter, runtime);
    for (int i = 0; i < 5; ++i) app.Frame();
    Check(presenter.Status().state == FrameGenState::kActive, "uncaptured: engaged");
    gpu.uncaptured = true;
    for (int i = 0; i < 6; ++i) app.Frame();
    const FrameGenStatus status = presenter.Status();
    Check(status.state == FrameGenState::kActive && status.failures == 0,
          "uncaptured: skipped frames are not failures and do not pause");
    Check(IsAppImage(runtime.Snapshot().back().swapchains), "uncaptured: the real frame is still shown");
    gpu.uncaptured = false;
    const std::uint64_t generated = presenter.Status().generated;
    for (int i = 0; i < 3; ++i) app.Frame();
    Check(presenter.Status().generated > generated, "uncaptured: generation resumes with captured frames");
    Check(!runtime.ordering_violation && !g_release_violation, "uncaptured: calls stayed ordered");
}

void TestSettingsAndSessionChanges() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    StartPresenter(presenter, gpu, FrameGenSynthesisMode::kInterpolate);
    App app(presenter, runtime);
    for (int i = 0; i < 4; ++i) app.Frame();
    Check(presenter.Status().state == FrameGenState::kActive, "engaged");

    // Turned off in settings mid-session: frames pass through; back on resumes.
    presenter.SetConfigured(false);
    Check(presenter.Status().state == FrameGenState::kOff, "settings turn a running session off");
    for (int i = 0; i < 4; ++i) Check(app.Frame().predictedDisplayPeriod == kPeriod, "off in settings passes through");
    presenter.SetConfigured(true);
    for (int i = 0; i < 4; ++i) app.Frame();
    Check(presenter.Status().state == FrameGenState::kActive, "settings turn it back on without a restart");

    // An engaged frame the layer never forwards must not hold the next wait.
    const XrFrameState abandoned = app.Wait();
    app.Begin();
    presenter.AbandonFrame(abandoned.predictedDisplayTime);
    const auto start = std::chrono::steady_clock::now();
    app.Wait();
    Check(std::chrono::steady_clock::now() - start < 150ms, "an abandoned frame does not hold the next wait");
    presenter.ResetFrames();
    Check(presenter.Status().state == FrameGenState::kWaiting, "a session state change starts over");
}

void TestUnavailableWithoutBackend() {
    FrameGenPresenter presenter;
    presenter.Start(kSession, nullptr, Dispatch(), nullptr, nullptr, [](const void*, std::string& error) {
        error = "no backend for this API";
        return std::unique_ptr<FrameGenGpu>();
    });
    Check(presenter.Started() && !presenter.OwnsPacing(), "a session without a backend leaves pacing alone");
    Check(presenter.Status().state == FrameGenState::kUnavailable &&
              presenter.OsdText() == "Unavailable" && presenter.OsdDetailText() == "No backend for this API",
          "unavailable reason reaches the OSD");
}

// --- Dynamic stand-by, GPU-aware pacing, pauses, telemetry --------------------------

// A game that works work[i % size] after each wait, then releases and ends
// its frame. `each` runs after every frame with its wait's state; true stops.
int RunWork(App& app, std::chrono::milliseconds duration, const std::vector<std::chrono::microseconds>& work,
            const std::function<bool(const XrFrameState&)>& each = {}) {
    const auto start = std::chrono::steady_clock::now();
    int frames = 0;
    while (std::chrono::steady_clock::now() - start < duration) {
        const XrFrameState state = app.Wait();
        app.Begin();
        SleepPrecise(std::chrono::steady_clock::now() + work[static_cast<std::size_t>(frames) % work.size()]);
        app.Release();
        Check(XR_SUCCEEDED(app.End(state.predictedDisplayTime)), "work: end");
        ++frames;
        if (each && each(state)) break;
    }
    return frames;
}

// Against a paced runtime, standing by, each frame takes ticks[i % size]
// refreshes (its work ends 3 ms before the last of them): {1, 2, 2} runs at
// 0.6x the refresh rate. Engaged, Dynamic paces the waits instead, at the
// game's own rate: the same work runs unquantized ({1, 2, 2}: 0.72x at
// 90 Hz), at most once a refresh.
int RunTicks(App& app, std::chrono::milliseconds duration, const std::vector<int>& ticks,
             const std::function<bool(const XrFrameState&)>& each = {}) {
    std::vector<std::chrono::microseconds> work;
    for (const int tick : ticks) {
        work.push_back(std::chrono::duration_cast<std::chrono::microseconds>(
                           std::chrono::nanoseconds(tick * app.runtime.period)) -
                       3ms);
    }
    return RunWork(app, duration, work, each);
}

bool Engaged(FrameGenPresenter& presenter) {
    const FrameGenStatus status = presenter.Status();
    return status.state == FrameGenState::kActive && status.threaded && !status.standby;
}

// A game whose frame times jitter about the refresh period: three light
// frames and one of two refreshes' work. Standing by, a paced runtime
// quantizes it to refreshes {1, 1, 1, 2} (0.8x); engaged at its own rate,
// released at once when late, it shows a real frame every refresh, with
// room to spare on a busy machine.
std::vector<std::chrono::microseconds> JitterWork(XrDuration period) {
    return {4ms, 4ms, 4ms, std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::nanoseconds(2 * period)) - 3ms};
}

// Runs a game at 0.6x the refresh rate until Dynamic engages (or fails the test).
void EngageDynamic(FrameGenPresenter& presenter, App& app, const std::string& name) {
    RunTicks(app, 3000ms, {1, 2, 2}, [&](const XrFrameState&) { return Engaged(presenter); });
    Check(Engaged(presenter), name + ": dynamic engages for a game at 0.6x the refresh rate");
}

const std::vector<std::chrono::microseconds> kLightWork{4ms};

// Extrapolating just in time, motion measured a refresh after the real
// frame's own (as NVIDIA's flow beside MSFS 2024 was, 2026-10-09): the
// refresh after a frame's own needs its motion before it is measured. The
// previous real frame's motion moves it instead (SynthesizeStale) rather
// than its exact copy standing still: those refreshes are distinct, every
// such write names the frame's previous, already measured, and nothing is
// written before its frame was captured. VECTORXR_FRAMEGEN_STALE_MOTION=0,
// or a backend that cannot, shows the exact copy as before.
void TestJitStaleMotion() {
    struct Run {
        FrameGenStatus status;
        int stale_writes{0};
        int wrong_motion{0};
        int uncaptured{0};
        int unmeasured_moves{0};
        bool ordered{true};
        int mismatched{0};
    };
    auto run = [](bool backend, bool enabled) {
        _putenv_s("VECTORXR_FRAMEGEN_STALE_MOTION", enabled ? "" : "0");
        FrameGenPresenter presenter;
        GpuLog gpu;
        gpu.stale = backend;
        Runtime runtime;
        runtime.paced = true;
        std::unique_ptr<App> owned;
        App* app = nullptr;
        StartJit(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::k2, app, runtime, owned);
        _putenv_s("VECTORXR_FRAMEGEN_STALE_MOTION", "");
        gpu.measure_lag = 35ms; // past the refresh after its own, up to a lead of two
        for (int i = 0; i < 3; ++i) app->Frame();
        RunWork(*app, 900ms, kLightWork);
        Run result;
        result.status = presenter.Status();
        result.stale_writes = gpu.stale_writes;
        result.wrong_motion = gpu.stale_wrong_motion;
        result.uncaptured = gpu.uncaptured_writes;
        result.unmeasured_moves = gpu.unmeasured_moves;
        result.mismatched = runtime.mismatched_images;
        presenter.Stop();
        result.ordered = !runtime.ordering_violation && !g_release_violation;
        return result;
    };
    const Run stale = run(true, true);
    const Run off = run(true, false);
    const Run unsupported = run(false, true);
    std::cerr << "  stale: " << stale.status.stale_motion << " stale, " << stale.status.unmeasured_copies
              << " unmeasured copies, distinct " << stale.status.distinct_fps << " of " << stale.status.output_fps
              << "; off: " << off.status.unmeasured_copies << " unmeasured copies, distinct " << off.status.distinct_fps
              << "; unsupported: " << unsupported.status.unmeasured_copies << " unmeasured copies" << std::endl;
    Check(off.status.unmeasured_copies > 10 && off.status.stale_motion == 0 && off.stale_writes == 0,
          "stale motion: off, moved frames whose motion is late are shown unchanged (" +
              std::to_string(off.status.unmeasured_copies) + ")");
    Check(stale.status.stale_motion > 10 && stale.stale_writes == static_cast<int>(stale.status.stale_motion) &&
              stale.status.unmeasured_copies * 4 < off.status.unmeasured_copies,
          "stale motion: the previous real frame's motion moves them instead (" +
              std::to_string(stale.status.stale_motion) + " moved so, " +
              std::to_string(stale.status.unmeasured_copies) + " unchanged)");
    Check(stale.wrong_motion == 0 && stale.uncaptured == 0 && stale.unmeasured_moves == 0,
          "stale motion: always the frame's previous, measured, from a captured frame (" +
              std::to_string(stale.wrong_motion) + " wrong, " + std::to_string(stale.uncaptured) + " uncaptured)");
    Check(stale.status.distinct_fps > off.status.distinct_fps + 5.0,
          "stale motion: more refreshes show a new frame (" + std::to_string(stale.status.distinct_fps) + " vs " +
              std::to_string(off.status.distinct_fps) + ")");
    Check(unsupported.status.stale_motion == 0 && unsupported.status.unmeasured_copies > 10 &&
              unsupported.status.failures == 0,
          "stale motion: a backend that cannot shows the exact copy, without a failure (" +
              std::to_string(unsupported.status.unmeasured_copies) + ")");
    for (const Run* r : {&stale, &off, &unsupported}) {
        Check(r->ordered && r->mismatched == 0, "stale motion: calls stayed ordered, images match their views");
    }
}

// Interpolating just in time with each real frame's motion measured late
// (35 ms after its capture): a refresh between two real frames needs the
// newer one's motion before it is measured. The older one moves on past
// itself instead (a cover frame) rather than the newer one being shown
// unchanged before its time, which jumps ahead and then holds: refreshes
// keep showing content of their own time. VECTORXR_FRAMEGEN_STALE_MOTION=0
// shows the newer one unchanged as before.
void TestJitInterpolateCoversLateMotion() {
    struct Run {
        FrameGenStatus status;
        double timeline{0.0};
        bool ordered{true};
    };
    auto run = [](bool enabled) {
        _putenv_s("VECTORXR_FRAMEGEN_STALE_MOTION", enabled ? "" : "0");
        FrameGenPresenter presenter;
        GpuLog gpu;
        Runtime runtime;
        runtime.paced = true;
        std::unique_ptr<App> owned;
        App* app = nullptr;
        StartJit(presenter, gpu, FrameGenSynthesisMode::kInterpolate, FrameGenMultiplier::k2, app, runtime, owned);
        _putenv_s("VECTORXR_FRAMEGEN_STALE_MOTION", "");
        app->eye_speed = 0.5;
        gpu.measure_lag = 35ms;
        for (int i = 0; i < 3; ++i) app->Frame();
        const std::size_t first = runtime.Submissions();
        RunWork(*app, 1200ms, kLightWork);
        Run result;
        result.status = presenter.Status();
        result.timeline = TimelineShare(runtime, first, 20, app->eye_speed);
        presenter.Stop();
        result.ordered = !runtime.ordering_violation && !g_release_violation;
        return result;
    };
    const Run cover = run(true);
    const Run off = run(false);
    std::cerr << "  cover: " << cover.status.stale_motion << " covered, " << cover.status.unmeasured_copies
              << " unchanged, timeline " << cover.timeline << "; off: " << off.status.unmeasured_copies
              << " unchanged, timeline " << off.timeline << std::endl;
    // The lead grows to make room for the motion (a few refreshes meet it
    // late meanwhile): each of those is a cover frame instead.
    Check(off.status.unmeasured_copies > 0 && off.status.stale_motion == 0,
          "interpolate late motion: off, the newer frame is shown unchanged (" +
              std::to_string(off.status.unmeasured_copies) + ")");
    Check(cover.status.stale_motion > 0 && cover.status.unmeasured_copies == 0,
          "interpolate late motion: the older frame moves on instead (" + std::to_string(cover.status.stale_motion) +
              " covered, " + std::to_string(cover.status.unmeasured_copies) + " unchanged)");
    Check(cover.timeline >= off.timeline - 0.02,
          "interpolate late motion: refreshes show content of their own time as often (" +
              std::to_string(cover.timeline) + " vs " + std::to_string(off.timeline) + ")");
    Check(cover.ordered && off.ordered, "interpolate late motion: calls stayed ordered");
}

// The game's frames reach the GPU history (captured) long before their
// motion is measured, or the other way round: an exact copy needs only its
// capture, a moved frame its measurement too; nothing is written early.
void TestJitCaptureVsMeasureLag() {
    for (const bool measure : {true, false}) {
        const std::string name = measure ? "measure lag" : "capture lag";
        FrameGenPresenter presenter;
        GpuLog gpu;
        Runtime runtime;
        runtime.paced = true;
        std::unique_ptr<App> owned;
        App* app = nullptr;
        StartJit(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::k2, app, runtime, owned);
        if (measure) {
            gpu.measure_lag = 35ms; // the refresh after a real frame's, up to a lead of two
        } else {
            gpu.capture_lag = 40ms; // later than the first leads
        }
        for (int i = 0; i < 3; ++i) app->Frame();
        const std::size_t first = runtime.Submissions();
        const auto start = std::chrono::steady_clock::now();
        RunWork(*app, 700ms, kLightWork);
        const double elapsed = Seconds(std::chrono::steady_clock::now() - start);
        const FrameGenStatus status = presenter.Status();
        Check(gpu.uncaptured_writes == 0 && gpu.unmeasured_moves == 0,
              name + ": nothing is written from a frame not on the GPU yet (" +
                  std::to_string(gpu.uncaptured_writes.load()) + " uncaptured, " +
                  std::to_string(gpu.unmeasured_moves.load()) + " unmeasured)");
        if (measure) {
            Check(status.unmeasured_copies > 0 && status.unready_capture == 0,
                  name + ": captured frames are shown, unmeasured ones unmoved (" +
                      std::to_string(status.unmeasured_copies) + " unmeasured copies, " +
                      std::to_string(status.unready_capture) + " uncaptured)");
        } else {
            Check(status.unready_capture > 0 && status.unmeasured_copies == 0,
                  name + ": frames not captured at their refresh are counted, never measured late (" +
                      std::to_string(status.unready_capture) + " uncaptured, " +
                      std::to_string(status.unmeasured_copies) + " unmeasured copies)");
        }
        const double refresh = 1e9 / static_cast<double>(kPeriod);
        Check(static_cast<double>(runtime.Submissions() - first) / elapsed > refresh * 0.85,
              name + ": every refresh gets a frame");
        presenter.Stop();
        Check(!runtime.ordering_violation && !g_release_violation, name + ": calls stayed ordered");
    }
}

// A game that runs frames ahead on its GPU: without GPU-aware pacing its
// frames queue behind each other and are captured late; holding its waits
// until the capture of the frame before the newest begun one has run leaves
// one frame queued, as a runtime does. After timeouts in a row, holding
// stops for the session. Waits on another thread than ends (a pipelined
// game's wait for frame N + 1 before frame N ends) still hold for the frame
// before frame N.
void TestGpuAwarePacing() {
    struct Run {
        int max_queued{0};
        double capture_ms{0.0};
        FrameGenStatus status;
    };
    auto run = [](const char* gate) {
        FrameGenPresenter presenter;
        GpuLog gpu;
        gpu.game_gpu = 26ms; // slower than two refreshes: the GPU sets the pace
        gpu.frames_ahead = 4;
        Runtime runtime;
        runtime.paced = true;
        std::unique_ptr<App> owned;
        App* app = nullptr;
        _putenv_s("VECTORXR_FRAMEGEN_GPU_AHEAD", gate);
        StartJit(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::k2, app, runtime, owned);
        _putenv_s("VECTORXR_FRAMEGEN_GPU_AHEAD", "");
        app->before_release = [&] { gpu.GameFrame(); };
        for (int i = 0; i < 3; ++i) app->Frame();
        RunWork(*app, 400ms, {2ms});
        {
            std::scoped_lock lock(gpu.timeline_mutex);
            gpu.max_queued = 0;
            gpu.capture_latency_sum_ms = 0.0;
            gpu.capture_latency_count = 0;
        }
        RunWork(*app, 900ms, {2ms});
        Run result;
        result.max_queued = gpu.max_queued;
        result.capture_ms = gpu.MeanCaptureLatencyMs();
        result.status = presenter.Status();
        presenter.Stop();
        Check(!runtime.ordering_violation && !g_release_violation, "gpu pacing: calls stayed ordered");
        return result;
    };
    const Run free = run("off");
    const Run held = run("always");
    Check(!free.status.gpu_gating && free.status.gpu_waits == 0, "gpu pacing: off never holds the game's waits");
    Check(held.status.gpu_gating && held.status.gpu_waits > 0, "gpu pacing: always holds the game's waits (" +
                                                                    std::to_string(held.status.gpu_waits) + ")");
    Check(free.max_queued >= 3 && held.max_queued <= 2,
          "gpu pacing: one game frame stays queued on the GPU (" + std::to_string(held.max_queued) + " held, " +
              std::to_string(free.max_queued) + " free)");
    Check(held.capture_ms < 0.8 * free.capture_ms,
          "gpu pacing: frames are captured sooner after their release (" + std::to_string(held.capture_ms) + " ms vs " +
              std::to_string(free.capture_ms) + " ms)");

    // A capture that never reports done: five timeouts in a row, then the
    // game's waits are no longer held.
    {
        FrameGenPresenter presenter;
        GpuLog gpu;
        Runtime runtime;
        runtime.paced = true;
        std::unique_ptr<App> owned;
        App* app = nullptr;
        _putenv_s("VECTORXR_FRAMEGEN_GPU_AHEAD", "always");
        StartJit(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::k2, app, runtime, owned);
        _putenv_s("VECTORXR_FRAMEGEN_GPU_AHEAD", "");
        for (int i = 0; i < 3; ++i) app->Frame();
        gpu.hold_captures = true;
        const auto start = std::chrono::steady_clock::now();
        const int frames = RunWork(*app, 900ms, kLightWork);
        const FrameGenStatus status = presenter.Status();
        Check(status.gpu_wait_timeouts == 5 && !status.gpu_gating,
              "gpu pacing: five timeouts in a row turn it off (" + std::to_string(status.gpu_wait_timeouts) + ")");
        Check(frames / Seconds(std::chrono::steady_clock::now() - start) > 30.0,
              "gpu pacing: the game keeps its pace after it turned off");
        presenter.Stop();
        Check(!runtime.ordering_violation && !g_release_violation, "gpu pacing timeouts: calls stayed ordered");
    }

    // Pipelined: each wait enters before the frame before it ends; it holds
    // for the captures released before the newest begun frame (the frame
    // before that one), never for that frame's own or an older one's.
    {
        FrameGenPresenter presenter;
        GpuLog gpu;
        gpu.game_gpu = 30ms;
        gpu.frames_ahead = 4;
        Runtime runtime;
        runtime.paced = true;
        std::unique_ptr<App> owned;
        App* app = nullptr;
        _putenv_s("VECTORXR_FRAMEGEN_GPU_AHEAD", "always");
        StartJit(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::k2, app, runtime, owned);
        _putenv_s("VECTORXR_FRAMEGEN_GPU_AHEAD", "");
        // FakeGpu::CaptureMark counts captures, as the presenter's marks do.
        app->before_begin = [&] { gpu.newest_begin_mark = static_cast<std::uint64_t>(gpu.captures.load()); };
        app->before_release = [&] { gpu.GameFrame(); };
        RunPipelined(*app, 900ms, 6ms, 14ms);
        std::size_t waits = 0, matched = 0;
        {
            std::scoped_lock lock(gpu.waits_mutex);
            waits = gpu.capture_waits.size();
            for (const auto& [mark, begin_mark] : gpu.capture_waits) matched += mark == begin_mark ? 1 : 0;
        }
        Check(waits > 10 && matched == waits,
              "gpu pacing: a wait holds for the captures before the newest begun frame (" + std::to_string(matched) +
                  " of " + std::to_string(waits) + ")");
        presenter.Stop();
        Check(!runtime.ordering_violation && !g_release_violation, "gpu pacing pipelined: calls stayed ordered");
    }

    // By default it arms on evidence: a game running frames ahead on its
    // GPU, engaged by Dynamic, has its frames captured late; within two
    // benefit guard windows its waits are held, and one frame stays queued.
    {
        FrameGenPresenter presenter;
        GpuLog gpu;
        gpu.game_gpu = 26ms;
        gpu.frames_ahead = 4;
        Runtime runtime;
        runtime.paced = true;
        std::unique_ptr<App> owned;
        App* app = nullptr;
        StartJit(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::kDynamic, app, runtime, owned);
        // What the late frames cost before holding starts stands nothing down here.
        FrameGenDynamicPolicy policy = GuardDynamic();
        policy.distinct_margin_fps = -1000.0;
        policy.unready_share = 2.0;
        presenter.SetDynamicPolicy(policy);
        app->before_release = [&] { gpu.GameFrame(); };
        RunWork(*app, 3000ms, {2ms}, [&](const XrFrameState&) { return Engaged(presenter); });
        Check(Engaged(presenter) && !presenter.Status().gpu_gating, "gpu pacing armed: engaged, not armed yet");
        const auto engaged = std::chrono::steady_clock::now();
        RunWork(*app, 2000ms, {2ms}, [&](const XrFrameState&) { return presenter.Status().gpu_gating; });
        const double armed_after = Seconds(std::chrono::steady_clock::now() - engaged);
        Check(presenter.Status().gpu_gating && armed_after < Seconds(policy.settle + 3 * policy.guard_window),
              "gpu pacing armed: frames captured late arm it within two windows (" + std::to_string(armed_after) +
                  " s)");
        RunWork(*app, 300ms, {2ms});
        {
            std::scoped_lock lock(gpu.timeline_mutex);
            gpu.max_queued = 0;
        }
        RunWork(*app, 600ms, {2ms});
        const FrameGenStatus status = presenter.Status();
        Check(Engaged(presenter) && status.dynamic_stand_downs == 0,
              "gpu pacing armed: stays engaged (" + status.dynamic_reason + ")");
        Check(status.gpu_waits > 0 && gpu.max_queued <= 2, "gpu pacing armed: one game frame stays queued (" +
                                                               std::to_string(gpu.max_queued.load()) + ")");
        presenter.Stop();
        Check(!runtime.ordering_violation && !g_release_violation, "gpu pacing armed: calls stayed ordered");
    }

    // A pipelined game whose frames reach the GPU in time (captured before
    // their refresh) gives no evidence: its waits are never held.
    {
        FrameGenPresenter presenter;
        GpuLog gpu;
        Runtime runtime;
        runtime.paced = true;
        std::unique_ptr<App> owned;
        App* app = nullptr;
        StartJit(presenter, gpu, FrameGenSynthesisMode::kInterpolate, FrameGenMultiplier::kDynamic, app, runtime, owned);
        presenter.SetDynamicPolicy(GuardDynamic());
        app->end_offset_periods = 1;
        RunPipelined(*app, 900ms, 16ms, 26ms, {}, nullptr, 8ms);
        Check(Engaged(presenter), "gpu pacing unarmed: dynamic engages");
        RunPipelined(*app, 2000ms, 16ms, 26ms, {}, nullptr, 8ms);
        const FrameGenStatus status = presenter.Status();
        Check(!status.gpu_gating && status.gpu_waits == 0, "gpu pacing unarmed: a game on time is never held");
        presenter.Stop();
        Check(!runtime.ordering_violation && !g_release_violation, "gpu pacing unarmed: calls stayed ordered");
    }

    // A GPU hitch (frames taking 150 ms for a while): waits time out in a
    // row, but captures keep finishing, so holding stays on (only a GPU that
    // makes no progress turns it off), and one frame stays queued after.
    {
        FrameGenPresenter presenter;
        GpuLog gpu;
        gpu.game_gpu = 8ms;
        gpu.frames_ahead = 4;
        Runtime runtime;
        runtime.paced = true;
        std::unique_ptr<App> owned;
        App* app = nullptr;
        _putenv_s("VECTORXR_FRAMEGEN_GPU_AHEAD", "always");
        StartJit(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::k2, app, runtime, owned);
        _putenv_s("VECTORXR_FRAMEGEN_GPU_AHEAD", "");
        app->before_release = [&] { gpu.GameFrame(); };
        for (int i = 0; i < 3; ++i) app->Frame();
        RunWork(*app, 400ms, {2ms});
        {
            std::scoped_lock lock(gpu.timeline_mutex);
            gpu.game_gpu = 150ms;
        }
        RunWork(*app, 900ms, {2ms});
        const FrameGenStatus hitch = presenter.Status();
        {
            std::scoped_lock lock(gpu.timeline_mutex);
            gpu.game_gpu = 8ms;
        }
        RunWork(*app, 500ms, {2ms});
        {
            std::scoped_lock lock(gpu.timeline_mutex);
            gpu.max_queued = 0;
        }
        RunWork(*app, 500ms, {2ms});
        const FrameGenStatus status = presenter.Status();
        Check(hitch.gpu_wait_timeouts >= 5 && status.gpu_gating,
              "gpu pacing hitch: timeouts while the GPU still makes progress keep holding on (" +
                  std::to_string(hitch.gpu_wait_timeouts) + " timeouts)");
        Check(gpu.max_queued <= 2, "gpu pacing hitch: one game frame stays queued afterwards (" +
                                       std::to_string(gpu.max_queued.load()) + ")");
        presenter.Stop();
        Check(!runtime.ordering_violation && !g_release_violation, "gpu pacing hitch: calls stayed ordered");
    }
}

// A real frame whose game frame is not on the GPU when its refresh first
// needs it is late, though its end came in time: the lead grows by a
// refresh and then holds (one ending early but captured just in time has no
// refresh to spare).
void TestUncapturedAtOwnRefreshIsLate() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    std::unique_ptr<App> owned;
    App* app = nullptr;
    StartJit(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::k2, app, runtime, owned);
    for (int i = 0; i < 3; ++i) app->Frame();
    RunWork(*app, 600ms, kLightWork);
    const FrameGenStatus settled = presenter.Status();
    Check(settled.lead_slots == 1, "uncaptured late: a quick game's lead shortens to one refresh (" +
                                       std::to_string(settled.lead_slots) + ")");
    // Captured a refresh and a quarter after release: after its one-refresh
    // lead, before a second.
    gpu.capture_lag = std::chrono::microseconds(kPeriod * 5 / 4 / 1000);
    RunWork(*app, 450ms, kLightWork);
    const FrameGenStatus grown = presenter.Status();
    RunWork(*app, 450ms, kLightWork);
    const FrameGenStatus held = presenter.Status();
    Check(grown.late_gpu > settled.late_gpu && grown.lead_slots >= 2 && grown.lead_slots <= 3,
          "uncaptured late: frames not on the GPU at their refresh lengthen the lead (" +
              std::to_string(grown.late_gpu - settled.late_gpu) + " late, lead " + std::to_string(grown.lead_slots) + ")");
    Check(grown.late_cpu == settled.late_cpu, "uncaptured late: their ends were on time");
    Check(held.lead_slots >= 2 && held.unready_capture - grown.unready_capture <= 2,
          "uncaptured late: the longer lead holds (lead " + std::to_string(held.lead_slots) + ", " +
              std::to_string(held.unready_capture - grown.unready_capture) + " more uncaptured)");
    Check(gpu.uncaptured_writes == 0, "uncaptured late: nothing written from them early");
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, "uncaptured late: calls stayed ordered");
}

// Dynamic standing by: a game at 0.96x the refresh rate passes straight
// through, at the runtime's period, and nothing is captured or analyzed.
void TestDynamicPassThroughNearRefresh() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    std::unique_ptr<App> owned;
    App* app = nullptr;
    StartJit(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::kDynamic, app, runtime, owned);
    presenter.SetDynamicPolicy(SteadyDynamic());
    bool refresh_period = true;
    const auto start = std::chrono::steady_clock::now();
    std::vector<int> ticks(24, 1);
    ticks.push_back(2); // 25 frames in 26 refreshes
    const int frames = RunTicks(*app, 1500ms, ticks, [&](const XrFrameState& state) {
        refresh_period = refresh_period && state.predictedDisplayPeriod == kPeriod;
        return false;
    });
    const double rate = frames / Seconds(std::chrono::steady_clock::now() - start);
    const double refresh = 1e9 / static_cast<double>(kPeriod);
    const FrameGenStatus status = presenter.Status();
    Check(rate > 0.9 * refresh, "standing by: the game runs at about 0.96x (" + std::to_string(rate) + " fps)");
    Check(status.standby && status.full_rate && status.state == FrameGenState::kActive && !status.threaded &&
              status.dynamic_engagements == 0,
          "standing by: a game near the refresh rate passes straight through");
    Check(gpu.captures == 0 && gpu.executes == 0, "standing by: nothing is captured or analyzed (" +
                                                      std::to_string(gpu.captures.load()) + " captures)");
    Check(refresh_period, "standing by: the game is told the runtime's period");
    Check(presenter.OsdText().find("Standby  /  Dynamic") != std::string::npos &&
              presenter.CompactOsdText().find("Standby") != std::string::npos &&
              presenter.OsdDescription().badge == "STBY",
          "standing by: the OSD says so (" + presenter.OsdText() + ")");
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, "standing by: calls stayed ordered");
}

// A game at 0.6x the refresh rate engages Dynamic once it has run below 0.9x
// for engage_after, and frames are generated from then on.
void TestDynamicEngagesBelow() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    std::unique_ptr<App> owned;
    App* app = nullptr;
    StartJit(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::kDynamic, app, runtime, owned);
    const auto start = std::chrono::steady_clock::now();
    EngageDynamic(presenter, *app, "engage");
    const double engaged_after = Seconds(std::chrono::steady_clock::now() - start);
    const FrameGenDynamicPolicy policy = QuickDynamic();
    const double limit = Seconds(policy.engage_after + policy.settle) + 0.8;
    Check(engaged_after >= Seconds(policy.engage_after) && engaged_after <= limit,
          "engage: after engage_after, within engage_after + settle (" + std::to_string(engaged_after) + " s)");
    RunTicks(*app, 400ms, {1, 2, 2});
    const FrameGenStatus status = presenter.Status();
    Check(status.dynamic_engagements == 1 && status.dynamic_reason.find("the game ran at") != std::string::npos,
          "engage: one engagement, with its reason (" + status.dynamic_reason + ")");
    Check(gpu.captures > 0 && gpu.analyzes > 0 && status.generated > 0,
          "engage: frames are generated once engaged (" + std::to_string(gpu.captures.load()) + " captures, " +
              std::to_string(gpu.analyzes.load()) + " analyses, " + std::to_string(status.generated) + " generated)");
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, "engage: calls stayed ordered");
}

// Engaged, Dynamic keeps the game at its own rate: a game taking 1.35
// refreshes a frame is never held in its waits (66.7 fps at 90 Hz), where a
// fixed 2x holds it at half the refresh rate; it is told the refresh
// period, every refresh gets a frame, and the refreshes it misses show
// generated frames. At 72, 90 and 120 Hz alike.
void TestDynamicOwnRate() {
    // The game's frames for `duration`: per second, and the mean time its
    // waits held it (refreshes).
    struct Pace {
        double rate{0.0};
        double held{0.0};
        bool told{true}; // every wait reported `period`
    };
    auto pace = [](App& app, std::chrono::milliseconds duration, std::chrono::microseconds work, XrDuration period,
                   XrDuration told) {
        Pace result;
        int frames = 0;
        double held_ms = 0.0;
        const auto start = std::chrono::steady_clock::now();
        while (std::chrono::steady_clock::now() - start < duration) {
            const auto waiting = std::chrono::steady_clock::now();
            const XrFrameState state = app.Wait();
            held_ms += Seconds(std::chrono::steady_clock::now() - waiting) * 1000.0;
            result.told = result.told && state.predictedDisplayPeriod == told;
            app.Begin();
            SleepPrecise(std::chrono::steady_clock::now() + work);
            app.Release();
            Check(XR_SUCCEEDED(app.End(state.predictedDisplayTime)), "own rate: end");
            ++frames;
        }
        result.rate = frames / Seconds(std::chrono::steady_clock::now() - start);
        result.held = held_ms / std::max(frames, 1) / (static_cast<double>(period) / 1e6);
        return result;
    };
    for (const int hz : {72, 90, 120}) {
        const std::string name = "own rate " + std::to_string(hz) + " Hz";
        FrameGenPresenter presenter;
        GpuLog gpu;
        Runtime runtime;
        runtime.paced = true;
        runtime.period = 1'000'000'000 / hz;
        std::unique_ptr<App> owned;
        App* app = nullptr;
        StartJit(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::kDynamic, app, runtime, owned);
        // The benefit guard judges every 300 ms window while engaged (three
        // or more below): staying engaged is its verdict, not its absence.
        presenter.SetDynamicPolicy(GuardDynamic());
        EngageDynamic(presenter, *app, name);
        const auto work = std::chrono::microseconds(runtime.period * 135 / 100 / 1000);
        RunWork(*app, 300ms, {work});
        auto moved = [&] {
            return SynthesesWhere(gpu, [](FrameGenSynthesisMode mode, float fraction) {
                return mode == FrameGenSynthesisMode::kExtrapolate && fraction > 0.0f;
            });
        };
        const int moved_before = moved();
        const std::size_t first = runtime.Submissions();
        const auto start = std::chrono::steady_clock::now();
        const Pace own = pace(*app, 1000ms, work, runtime.period, runtime.period);
        const double elapsed = Seconds(std::chrono::steady_clock::now() - start);
        const double refresh = 1e9 / static_cast<double>(runtime.period);
        Check(own.held < 0.15, name + ": the game's waits never hold it (" + std::to_string(own.held) +
                                   " refreshes a frame)");
        Check(own.rate > refresh / 2 * 1.1 && own.rate < refresh,
              name + ": it runs at its own rate, between half the refresh rate and the refresh rate (" +
                  std::to_string(own.rate) + " fps)");
        Check(own.told, name + ": the game is told the refresh period");
        Check(static_cast<double>(runtime.Submissions() - first) / elapsed > refresh * 0.85,
              name + ": every refresh gets a frame");
        const double gaps = (refresh - own.rate) * elapsed;
        Check(moved() - moved_before > gaps * 0.6, name + ": generated frames fill the refreshes the game misses (" +
                                                       std::to_string(moved() - moved_before) + " of about " +
                                                       std::to_string(gaps) + ")");
        const FrameGenStatus status = presenter.Status();
        Check(status.distinct_fps > 0.85 * status.output_fps,
              name + ": every refresh is a new frame (" + std::to_string(status.distinct_fps) + " of " +
                  std::to_string(status.output_fps) + " fps)");
        Check(Engaged(presenter) && status.dynamic_stand_downs == 0, name + ": stays engaged");
        presenter.Stop();
        Check(!runtime.ordering_violation && !g_release_violation, name + ": calls stayed ordered");
    }
    // Fixed 2x: the same game is held at half the refresh rate (its waits
    // hold it most of a refresh a frame), told two refreshes per frame.
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    std::unique_ptr<App> owned;
    App* app = nullptr;
    StartJit(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::k2, app, runtime, owned);
    for (int i = 0; i < 3; ++i) app->Frame();
    const auto work = std::chrono::microseconds(kPeriod * 135 / 100 / 1000);
    RunWork(*app, 300ms, {work});
    const Pace held = pace(*app, 800ms, work, kPeriod, 2 * kPeriod);
    const double half = 1e9 / static_cast<double>(kPeriod) / 2;
    Check(held.rate > half * 0.9 && held.rate < half * 1.1 && held.held > 0.25,
          "fixed 2x: held at half the refresh rate (" + std::to_string(held.rate) + " fps, held " +
              std::to_string(held.held) + " refreshes a frame)");
    Check(held.told, "fixed 2x: the game is told two refreshes per frame");
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, "fixed 2x: calls stayed ordered");
}

// Between the thresholds nothing changes: standing by at 0.92x stays standing
// by, engaged at 0.92x stays engaged. After a stand-down nothing engages
// until the hold has passed, however slow the game.
void TestDynamicHysteresis() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    std::unique_ptr<App> owned;
    App* app = nullptr;
    StartJit(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::kDynamic, app, runtime, owned);
    FrameGenDynamicPolicy policy = GuardDynamic();
    policy.engage_after = SteadyDynamic().engage_after;
    presenter.SetDynamicPolicy(policy);
    std::vector<int> between(11, 1);
    between.push_back(2); // 0.92x
    RunTicks(*app, 700ms, between);
    Check(presenter.Status().standby && presenter.Status().dynamic_engagements == 0,
          "hysteresis: 0.92x stays standing by");
    presenter.SetDynamicPolicy(GuardDynamic());
    EngageDynamic(presenter, *app, "hysteresis");
    // Engaged, the game runs at its own rate: 0.92x is a frame of 1.09
    // refreshes' work. Long enough for the guard to judge three windows.
    RunWork(*app, 1300ms, {std::chrono::microseconds(kPeriod * 109 / 100 / 1000)});
    FrameGenStatus status = presenter.Status();
    Check(Engaged(presenter) && status.dynamic_engagements == 1 && status.dynamic_stand_downs == 0,
          "hysteresis: 0.92x stays engaged");
    // Motion never measured: nothing new to show, and the game slower
    // than standing by; the guard stands down.
    gpu.measure_lag = 1s;
    RunTicks(*app, 3000ms, {3}, [&](const XrFrameState&) { return presenter.Status().standby; });
    Check(presenter.Status().standby && presenter.Status().dynamic_stand_downs == 1, "hysteresis: the guard stands down");
    const auto stood_down = std::chrono::steady_clock::now();
    gpu.measure_lag = 0us;
    RunTicks(*app, 3000ms, {1, 2, 2}, [&](const XrFrameState&) { return Engaged(presenter); });
    const double held = Seconds(std::chrono::steady_clock::now() - stood_down);
    status = presenter.Status();
    Check(Engaged(presenter) && status.dynamic_engagements == 2,
          "hysteresis: engages again after the hold once the fault is gone");
    Check(held >= Seconds(GuardDynamic().hold), "hysteresis: nothing engages inside the hold (" + std::to_string(held) + " s)");
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, "hysteresis: calls stayed ordered");
}

// The benefit guard stands down on each trigger, after two failing windows:
// (a) no more distinct frames than the game alone, (b) too few generated
// frames, (c) real frames on the GPU too late, (d) motion measured too late.
// (b), (c) and (d) judge only an engagement not showing more distinct frames
// than the game did alone, so (a) fails with them; a cause is named before
// that effect. The other causes are turned off for each. The game, engaged
// at its own rate, runs slower than it did standing by. After the hold,
// with the fault gone, it engages again.
void TestBenefitGuardBacksOff() {
    struct Case {
        const char* name;
        const char* reason;
        std::function<void(GpuLog&)> fault;
        std::function<void(FrameGenDynamicPolicy&)> isolate;
        std::vector<int> fault_ticks{3}; // the game's frames while the fault lasts
        FrameGenSynthesisMode mode{FrameGenSynthesisMode::kExtrapolate};
    };
    const std::vector<Case> cases{
        {"guard (a)", "distinct frames/s", [](GpuLog& gpu) { gpu.measure_lag = 1s; },
         [](FrameGenDynamicPolicy& policy) {
             policy.generated_share = 0.0;
             policy.late_analyses_share = 2.0;
         }},
        {"guard (b)", "too few", [](GpuLog& gpu) { gpu.measure_lag = 1s; },
         [](FrameGenDynamicPolicy& policy) { policy.late_analyses_share = 2.0; }},
        {"guard (c)", "reached the GPU too late", [](GpuLog& gpu) { gpu.capture_lag = 150ms; },
         [](FrameGenDynamicPolicy& policy) {
             policy.generated_share = 0.0;
             policy.late_analyses_share = 2.0;
         },
         {1, 2, 2}},
        {"guard (d)", "measured too late",
         [](GpuLog& gpu) { gpu.measure_lag = std::chrono::microseconds(4 * kPeriod / 1000); },
         [](FrameGenDynamicPolicy& policy) {
             policy.generated_share = 0.0;
             policy.unready_share = 2.0;
         }},
        // Interpolating, the frames between real frames need the newer one's
        // motion at the refresh after the older one's: measured later than
        // any lead makes up for.
        {"guard (d) interpolating", "measured too late", [](GpuLog& gpu) { gpu.measure_lag = 120ms; },
         [](FrameGenDynamicPolicy& policy) {
             policy.generated_share = 0.0;
             policy.unready_share = 2.0;
         },
         {3}, FrameGenSynthesisMode::kInterpolate},
    };
    for (const Case& test : cases) {
        const std::string name = test.name;
        FrameGenPresenter presenter;
        GpuLog gpu;
        Runtime runtime;
        runtime.paced = true;
        std::unique_ptr<App> owned;
        App* app = nullptr;
        StartJit(presenter, gpu, test.mode, FrameGenMultiplier::kDynamic, app, runtime, owned);
        FrameGenDynamicPolicy policy = GuardDynamic();
        test.isolate(policy);
        policy.game_rate_share = 0.0; // (e): each fault slows the game too (TestBenefitGuardGameSlowedByEngaging)
        presenter.SetDynamicPolicy(policy);
        EngageDynamic(presenter, *app, name);
        RunTicks(*app, 300ms, {1, 2, 2});
        Check(Engaged(presenter), name + ": no stand-down without a fault");
        test.fault(gpu);
        RunTicks(*app, 3000ms, test.fault_ticks, [&](const XrFrameState&) { return presenter.Status().standby; });
        FrameGenStatus status = presenter.Status();
        Check(status.standby && status.dynamic_stand_downs == 1 &&
                  status.dynamic_reason.find(test.reason) != std::string::npos,
              name + ": stands down (" + status.dynamic_reason + ")");
        RunTicks(*app, 100ms, {1, 2, 2});
        Check(!presenter.Status().threaded, name + ": frames pass straight through");
        if (name == "guard (a)") {
            gpu.measure_lag = 0us;
            RunTicks(*app, 3000ms, {1, 2, 2}, [&](const XrFrameState&) { return Engaged(presenter); });
            status = presenter.Status();
            Check(Engaged(presenter) && status.dynamic_engagements == 2,
                  name + ": engages again after the hold once the fault is gone");
        }
        presenter.Stop();
        Check(!runtime.ordering_violation && !g_release_violation, name + ": calls stayed ordered");
    }
}

// (e) The game itself slowed by engaging: a game passing through at 45 fps
// that runs at 17 engaged still shows 90 distinct frames a second, the
// generated ones filling every refresh, so (a)-(d) never fail; the guard
// passes frames straight through to compare, finds the game faster there,
// stands down (held as any stand-down), and the game runs at its own rate
// again. One that keeps most of its rate engaged (45 to 40, Frame
// Generation's own GPU cost) stays engaged; one whose scene slows it as
// much passing through is engaged again at once, without a stand-down. DCS
// on a 4080 SUPER through the Direct3D 11 bridge, 2026-10-22: 44-71 fps
// passing through, 17 engaged with the GPU half idle, engaged 90 s until
// Frame Generation was turned off.
void TestBenefitGuardGameSlowedByEngaging() {
    struct Case {
        const char* name;
        std::chrono::microseconds engaged_work;
        bool stands_down;
        bool scene{false}; // the engaged work holds passing through too, once engaged
    };
    const auto through_work = std::chrono::microseconds(19'000); // two refreshes: 45 fps passing through
    const std::vector<Case> cases{
        {"slowed by engaging", std::chrono::microseconds(58'000), true},
        {"own cost engaged", std::chrono::microseconds(25'000), false},
        {"heavier scene", std::chrono::microseconds(58'000), false, true},
    };
    for (const FrameGenSynthesisMode mode : {FrameGenSynthesisMode::kInterpolate, FrameGenSynthesisMode::kExtrapolate}) {
        for (const Case& test : cases) {
            const std::string name = std::string(test.name) +
                                     (mode == FrameGenSynthesisMode::kInterpolate ? " (interpolate)" : " (extrapolate)");
            FrameGenPresenter presenter;
            GpuLog gpu;
            Runtime runtime;
            runtime.paced = true;
            std::unique_ptr<App> owned;
            App* app = nullptr;
            StartJit(presenter, gpu, mode, FrameGenMultiplier::kDynamic, app, runtime, owned);
            FrameGenDynamicPolicy policy = GuardDynamic();
            policy.hold = 3000ms; // long enough to see the game's rate standing by
            presenter.SetDynamicPolicy(policy);
            // The game's frame takes its engaged time while Frame Generation
            // presents from its thread, as the DCS frames did on its GPU.
            bool heavier = false;
            auto frames = [&](std::chrono::milliseconds duration, const std::function<bool()>& until = {}) {
                const auto start = std::chrono::steady_clock::now();
                int count = 0;
                while (std::chrono::steady_clock::now() - start < duration) {
                    const XrFrameState state = app->Wait();
                    app->Begin();
                    heavier = heavier || (test.scene && Engaged(presenter));
                    SleepPrecise(std::chrono::steady_clock::now() +
                                 (heavier || Engaged(presenter) ? test.engaged_work : through_work));
                    app->Release();
                    Check(XR_SUCCEEDED(app->End(state.predictedDisplayTime)), name + ": end");
                    ++count;
                    if (until && until()) break;
                }
                return count / Seconds(std::chrono::steady_clock::now() - start);
            };
            frames(3000ms, [&] { return Engaged(presenter); });
            Check(Engaged(presenter), name + ": dynamic engages for a game at half the refresh rate");
            frames(4000ms, [&] {
                const FrameGenStatus now = presenter.Status();
                return now.dynamic_stand_downs > 0 || now.dynamic_engagements > 1;
            });
            frames(300ms); // engaging again takes a few frames
            FrameGenStatus status = presenter.Status();
            if (test.scene) {
                Check(Engaged(presenter) && status.dynamic_stand_downs == 0 && status.dynamic_engagements == 2,
                      name + ": engaged again at once, no stand-down (" + status.dynamic_reason + ")");
            } else if (!test.stands_down) {
                Check(Engaged(presenter) && status.dynamic_stand_downs == 0 && status.dynamic_engagements == 1,
                      name + ": stays engaged (" + status.dynamic_reason + ")");
            } else {
                Check(status.standby && status.dynamic_stand_downs == 1 &&
                          status.dynamic_reason.find("engaged against") != std::string::npos,
                      name + ": stands down on the game's own rate (" + status.dynamic_reason + ")");
                frames(300ms);
                const double after = frames(700ms);
                Check(presenter.Status().standby && after > 35.0,
                      name + ": the game runs at its own rate again (" + std::to_string(after) + " fps)");
            }
            presenter.Stop();
            Check(!runtime.ordering_violation && !g_release_violation, name + ": calls stayed ordered");
        }
    }
}

// A guard window left out (a pause, a loading frame) is not evidence for
// GPU-aware pacing either: a GPU stall's frames, captured seconds after
// their refresh before the game paused, are a hitch, not a game running
// frames ahead on its GPU (DCS 2026-10-22: a 2.5 s pause with frames
// "captured 2444.7 ms after their refresh" armed it for the session).
void TestGpuPacingIgnoresPausedWindows() {
    SessionLog log("paused-windows");
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    std::unique_ptr<App> owned;
    App* app = nullptr;
    StartJit(presenter, gpu, FrameGenSynthesisMode::kInterpolate, FrameGenMultiplier::kDynamic, app, runtime, owned,
             log.logger.get());
    FrameGenDynamicPolicy policy = GuardDynamic();
    policy.distinct_margin_fps = -1000.0; // always winning: the pauses stand nothing down
    presenter.SetDynamicPolicy(policy);
    presenter.SetSummaryInterval(1000ms); // the summaries' windows are evidence too
    EngageDynamic(presenter, *app, "paused windows");
    RunTicks(*app, 900ms, {1, 2, 2});
    Check(Engaged(presenter) && !presenter.Status().gpu_gating, "paused windows: engaged, not holding waits");
    for (int i = 0; i < 3; ++i) {
        gpu.capture_lag = 2400ms; // the GPU stalls...
        RunTicks(*app, 300ms, {1, 2, 2});
        gpu.capture_lag = 0us;
        std::this_thread::sleep_for(2500ms); // ...and the game sends nothing
        RunTicks(*app, 700ms, {1, 2, 2});
    }
    const FrameGenStatus status = presenter.Status();
    presenter.Stop();
    const std::vector<std::string> armed = log.Lines("holds the game's waits");
    Check(!status.gpu_gating && status.gpu_waits == 0 && armed.empty(),
          "paused windows: pauses never arm GPU-aware pacing (" + std::to_string(status.gpu_waits) + " waits" +
              (armed.empty() ? std::string() : ": " + armed.front()) + ")");
    Check(!runtime.ordering_violation && !g_release_violation, "paused windows: calls stayed ordered");
}

// Real frames on the GPU too late for more than (c)'s share of refreshes do
// not stand down an engagement showing more distinct frames than the game
// alone (DCS, flight 2: a hitch's late frames in two 2.5 s windows stood
// down an engagement filling the refresh rate, for 20-80 s).
void TestWinningEngagementSurvivesLateCaptures() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    std::unique_ptr<App> owned;
    App* app = nullptr;
    StartJit(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::kDynamic, app, runtime, owned);
    FrameGenDynamicPolicy policy = GuardDynamic();
    policy.distinct_margin_fps = -1000.0; // always winning
    policy.generated_share = 0.0;
    policy.late_analyses_share = 2.0;
    // (e) off: the fake's fixed capture latency holds the game's waits to it
    // once GPU-aware pacing arms, which a real GPU's queue would not.
    policy.game_rate_share = 0.0;
    presenter.SetDynamicPolicy(policy);
    EngageDynamic(presenter, *app, "winning late captures");
    RunTicks(*app, 300ms, {1, 2, 2});
    const FrameGenStatus before = presenter.Status();
    gpu.capture_lag = 150ms;
    RunTicks(*app, 3000ms, {1, 2, 2});
    const FrameGenStatus status = presenter.Status();
    const double refreshes = 3.0 * 1e9 / static_cast<double>(kPeriod);
    Check(static_cast<double>(status.unready_capture - before.unready_capture) > policy.unready_share * refreshes,
          "winning late captures: real frames reached the GPU late for more than (c)'s share (" +
              std::to_string(status.unready_capture - before.unready_capture) + " uncaptured)");
    Check(Engaged(presenter) && status.dynamic_stand_downs == 0,
          "winning late captures: the engagement stays (" + status.dynamic_reason + ")");
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, "winning late captures: calls stayed ordered");
}

// NVIDIA's optical flow hardware chosen (SetInterpolateOnShaders, the
// default): interpolating in Dynamic, motion is measured on the shader cores;
// extrapolating, and interpolating at a fixed rate, on the hardware.
void TestInterpolateOnShaders() {
    for (const FrameGenSynthesisMode mode : {FrameGenSynthesisMode::kInterpolate, FrameGenSynthesisMode::kExtrapolate}) {
        const bool interpolate = mode == FrameGenSynthesisMode::kInterpolate;
        const std::string name = interpolate ? "interpolate on shaders" : "extrapolate on hardware";
        FrameGenPresenter presenter;
        GpuLog gpu;
        Runtime runtime;
        runtime.paced = true;
        std::unique_ptr<App> owned;
        App* app = nullptr;
        StartJit(presenter, gpu, mode, FrameGenMultiplier::kDynamic, app, runtime, owned);
        presenter.SetInterpolateOnShaders(true);
        FrameGenResolvedSettings settings;
        settings.enabled = true;
        settings.synthesis_mode = mode;
        settings.multiplier = FrameGenMultiplier::kDynamic;
        settings.motion_estimation = FrameGenMotionEstimation::kHardware;
        presenter.Configure(settings);
        EngageDynamic(presenter, *app, name);
        const int before = gpu.executes;
        RunTicks(*app, 300ms, {1, 2, 2});
        presenter.Stop();
        Check(gpu.executes > before, name + ": real frames were analyzed");
        Check(gpu.tuning.hardware_flow == !interpolate,
              name + ": motion measured on the " + (gpu.tuning.hardware_flow ? "hardware" : "shader cores"));
        Check(!runtime.ordering_violation && !g_release_violation, name + ": calls stayed ordered");
    }
    // At a fixed rate the game is held to every second refresh: interpolating
    // keeps the hardware.
    const std::string name = "interpolate at 2x on hardware";
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    std::unique_ptr<App> owned;
    App* app = nullptr;
    StartJit(presenter, gpu, FrameGenSynthesisMode::kInterpolate, FrameGenMultiplier::k2, app, runtime, owned);
    presenter.SetInterpolateOnShaders(true);
    FrameGenResolvedSettings settings;
    settings.enabled = true;
    settings.synthesis_mode = FrameGenSynthesisMode::kInterpolate;
    settings.multiplier = FrameGenMultiplier::k2;
    settings.motion_estimation = FrameGenMotionEstimation::kHardware;
    presenter.Configure(settings);
    RunTicks(*app, 300ms, {2});
    const int before = gpu.executes;
    RunTicks(*app, 300ms, {2});
    presenter.Stop();
    Check(gpu.executes > before, name + ": real frames were analyzed");
    Check(gpu.tuning.hardware_flow,
          name + ": motion measured on the " + (gpu.tuning.hardware_flow ? "hardware" : "shader cores"));
    Check(!runtime.ordering_violation && !g_release_violation, name + ": calls stayed ordered");
}

// Interpolate with NVIDIA's optical flow hardware chosen, switched during
// play between 2x and Dynamic: the motion source follows each switch (a
// settings change, never per frame), and the presenter keeps running.
void TestInterpolateSourceFollowsLiveSwitch() {
    const std::string name = "interpolate source follows live switches";
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    std::unique_ptr<App> owned;
    App* app = nullptr;
    StartJit(presenter, gpu, FrameGenSynthesisMode::kInterpolate, FrameGenMultiplier::k2, app, runtime, owned);
    presenter.SetInterpolateOnShaders(true);
    FrameGenResolvedSettings settings;
    settings.enabled = true;
    settings.synthesis_mode = FrameGenSynthesisMode::kInterpolate;
    settings.multiplier = FrameGenMultiplier::k2;
    settings.motion_estimation = FrameGenMotionEstimation::kHardware;
    presenter.Configure(settings);
    RunTicks(*app, 300ms, {2});
    int before = gpu.executes;
    RunTicks(*app, 300ms, {2});
    Check(gpu.executes > before && gpu.tuning.hardware_flow, name + ": at 2x on the hardware");
    settings.multiplier = FrameGenMultiplier::kDynamic;
    presenter.Configure(settings);
    EngageDynamic(presenter, *app, name);
    before = gpu.executes;
    RunTicks(*app, 300ms, {1, 2, 2});
    Check(gpu.executes > before && !gpu.tuning.hardware_flow, name + ": in Dynamic on the shader cores");
    settings.multiplier = FrameGenMultiplier::k2;
    presenter.Configure(settings);
    RunTicks(*app, 300ms, {2});
    before = gpu.executes;
    RunTicks(*app, 300ms, {2});
    Check(gpu.executes > before && gpu.tuning.hardware_flow, name + ": back at 2x on the hardware");
    Check(presenter.Status().threaded, name + ": the presenter thread kept running");
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, name + ": calls stayed ordered");
}

// Engaged without a guard trigger for probe_after, Dynamic stands by to see
// whether the game holds the refresh rate alone: a game still slow engages
// again and the next probe waits twice as long; a game holding 0.95x stays
// standing by. Probes come only while the game, engaged at its own rate,
// runs near what standing by needs: one far below never probes.
void TestDynamicProbe() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    std::unique_ptr<App> owned;
    App* app = nullptr;
    StartJit(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::kDynamic, app, runtime, owned);
    FrameGenDynamicPolicy policy = GuardDynamic();
    policy.probe_after = 500ms;
    policy.probe_max = 4s;
    presenter.SetDynamicPolicy(policy);
    EngageDynamic(presenter, *app, "probe");
    // Engaged at 0.72x of the refresh rate ({1, 2, 2} at its own rate):
    // standing by it would not come near 0.95x.
    RunTicks(*app, 1200ms, {1, 2, 2});
    Check(Engaged(presenter) && presenter.Status().dynamic_probes == 0,
          "probe: a game far below the refresh rate engaged is not probed (" +
              std::to_string(presenter.Status().dynamic_probes) + " probes)");
    // Quantized to 0.8x standing by, about the refresh rate engaged.
    const auto quantized = JitterWork(runtime.period);
    auto engaged_for = [&](std::uint64_t probes) {
        const auto start = std::chrono::steady_clock::now();
        RunWork(*app, 4000ms, quantized, [&](const XrFrameState&) { return presenter.Status().dynamic_probes >= probes; });
        return Seconds(std::chrono::steady_clock::now() - start);
    };
    const double first = engaged_for(1);
    Check(presenter.Status().dynamic_probes == 1 && first < 2.0,
          "probe: probes once the game runs near the refresh rate engaged (" + std::to_string(first) + " s)");
    RunWork(*app, 3000ms, quantized, [&](const XrFrameState&) { return Engaged(presenter); });
    Check(Engaged(presenter) && presenter.Status().dynamic_engagements == 2,
          "probe: a game still below 0.95x engages again");
    const double second = engaged_for(2);
    Check(presenter.Status().dynamic_probes == 2 && second >= 0.95,
          "probe: a failed probe doubles the wait before the next (" + std::to_string(first) + " s, then " +
              std::to_string(second) + " s)");
    // The game now holds the refresh rate (with room to spare, so a busy
    // machine does not make it miss refreshes): the probe succeeds and stays.
    RunWork(*app, 1100ms, kLightWork);
    const FrameGenStatus status = presenter.Status();
    Check(status.standby && !status.threaded && status.dynamic_engagements == 2 &&
              status.dynamic_reason.find("the game runs at") == 0,
          "probe: a game holding the refresh rate stays standing by (" + status.dynamic_reason + ")");
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, "probe: calls stayed ordered");
}

// Each real frame has a refresh of its own, extrapolating too: a 72 Hz game
// waited every refresh (Dynamic runs it at its own rate) whose lead shortens
// would give two frames the same refresh, and the older would never be shown.
void TestExtrapolateDuplicateTargetGuard() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    runtime.period = 13'888'889;
    std::unique_ptr<App> owned;
    App* app = nullptr;
    StartJit(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::kDynamic, app, runtime, owned);
    FrameGenDynamicPolicy policy = QuickDynamic();
    policy.settle = 60s; // no guard or probe decisions here
    presenter.SetDynamicPolicy(policy);
    EngageDynamic(presenter, *app, "duplicate targets");
    const int analyzed_before = gpu.analyzes;
    const std::uint64_t late_before = presenter.Status().late_cpu;
    std::vector<XrTime> predicted;
    RunTicks(*app, 1200ms, {1}, [&](const XrFrameState& state) {
        predicted.push_back(state.predictedDisplayTime);
        return false;
    });
    const FrameGenStatus status = presenter.Status();
    Check(status.lead_slots <= 2, "duplicate targets: the lead shortened (" + std::to_string(status.lead_slots) + ")");
    for (std::size_t i = 1; i < predicted.size(); ++i) {
        Check(predicted[i] - predicted[i - 1] >= runtime.period / 2,
              "duplicate targets: consecutive frames are told refreshes apart (" +
                  std::to_string(predicted[i] - predicted[i - 1]) + " ns at frame " + std::to_string(i) + ")");
    }
    std::set<std::uint64_t> exact;
    {
        std::scoped_lock lock(gpu.syntheses_mutex);
        for (const GpuLog::Synthesis& entry : gpu.syntheses) {
            if ((entry.mode == FrameGenSynthesisMode::kInterpolate && entry.fraction == 1.0f) ||
                (entry.mode == FrameGenSynthesisMode::kExtrapolate && entry.fraction == 0.0f)) {
                exact.insert(entry.frame);
            }
        }
    }
    std::uint64_t missing = 0;
    for (int id = analyzed_before + 1; id + 3 <= gpu.analyzes; ++id) {
        missing += exact.count(static_cast<std::uint64_t>(id)) ? 0 : 1;
    }
    Check(missing <= status.late_cpu - late_before,
          "duplicate targets: every analysed frame on time gets its exact copy (" + std::to_string(missing) + " missing)");
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, "duplicate targets: calls stayed ordered");
}

// A game that stops sending frames: its last frame moves on for at most four
// of its intervals (and never past the pause limit, at least 250 ms and four
// of the game's frame intervals), then shows unchanged; the frame after the
// gap is not measured against the one before it (no motion across the gap),
// and refreshes show their own time again from the next.
void TestNoExtrapolationAcrossPauses() {
    for (const auto pause : {1000ms, 400ms, 2100ms}) {
        const std::string name = "pause " + std::to_string(pause.count()) + " ms";
        FrameGenPresenter presenter;
        GpuLog gpu;
        Runtime runtime;
        runtime.paced = true;
        std::unique_ptr<App> owned;
        App* app = nullptr;
        StartJit(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::k4, app, runtime, owned);
        app->eye_speed = 0.5;
        for (int i = 0; i < 3; ++i) app->Frame();
        RunWork(*app, 500ms, kLightWork);
        const auto last_end = std::chrono::steady_clock::now();
        const float source_x = app->views[0].pose.position.x;
        const std::size_t first_stalled = runtime.Submissions();
        const FrameGenStatus before = presenter.Status();
        std::size_t syntheses_before = 0;
        {
            std::scoped_lock lock(gpu.syntheses_mutex);
            syntheses_before = gpu.syntheses.size();
        }
        SleepPrecise(last_end + pause);
        const FrameGenStatus paused = presenter.Status();
        {
            std::scoped_lock lock(g_xr_mutex);
            // Time keeps advancing in the runtime while the game submits
            // nothing. Depth-based eye correction is bounded by the same
            // single real-frame interval as the image's optical-flow warp;
            // it must not accumulate a translation throughout a load.
            const double one_interval = app->eye_speed * static_cast<double>(4 * kPeriod) / 1e9;
            for (std::size_t i = first_stalled; i < runtime.submitted_left_x.size(); ++i) {
                const float x = runtime.submitted_left_x[i];
                Check(std::isfinite(x) && x <= source_x + one_interval + 1e-5,
                      name + ": a frozen source never accumulates eye translation");
            }
            Check(!runtime.submitted_left_x.empty() && std::abs(runtime.submitted_left_x.back() - source_x) < 1e-5,
                  name + ": a long stall ends on the unchanged source pose");
        }
        // Up to the last frame's refresh (its lead) the one before is still
        // moved on; past it, at most four intervals of four refreshes at 4x.
        Check(paused.generated - before.generated <= 16 + before.lead_slots + 1,
              name + ": the last frame moves on a few intervals only (" +
                  std::to_string(paused.generated - before.generated) + " generated, lead " +
                  std::to_string(before.lead_slots) + ")");
        // Its refresh is its lead after its wait, which came right before
        // its end; then four intervals, and a refresh to spare.
        const auto moves_until = last_end + std::chrono::nanoseconds((before.lead_slots + 16 + 1) * kPeriod);
        int moved_late = 0;
        {
            std::scoped_lock lock(gpu.syntheses_mutex);
            for (std::size_t i = syntheses_before; i < gpu.syntheses.size(); ++i) {
                const GpuLog::Synthesis& entry = gpu.syntheses[i];
                moved_late += entry.mode == FrameGenSynthesisMode::kExtrapolate && entry.fraction > 0.0f &&
                                      entry.at > moves_until
                                  ? 1
                                  : 0;
            }
        }
        Check(moved_late == 0, name + ": nothing moves past four intervals (" + std::to_string(moved_late) + ")");
        std::size_t syntheses_resumed = 0;
        {
            std::scoped_lock lock(gpu.syntheses_mutex);
            syntheses_resumed = gpu.syntheses.size();
        }
        const std::size_t resumed = runtime.Submissions();
        RunWork(*app, 600ms, kLightWork);
        const FrameGenStatus after = presenter.Status();
        Check(after.pauses == before.pauses + 1, name + ": the gap is counted as a pause");
        int tiny = 0;
        {
            std::scoped_lock lock(gpu.syntheses_mutex);
            for (std::size_t i = syntheses_resumed; i < gpu.syntheses.size(); ++i) {
                const GpuLog::Synthesis& entry = gpu.syntheses[i];
                tiny += entry.mode == FrameGenSynthesisMode::kExtrapolate && entry.fraction > 0.0f && entry.fraction < 0.2f
                            ? 1
                            : 0;
            }
        }
        Check(tiny == 0, name + ": no motion is measured across the gap (" + std::to_string(tiny) + " frames barely moved)");
        double worst = 0.0;
        const double timeline = TimelineShare(runtime, resumed, 8, app->eye_speed, &worst);
        Check(timeline > 0.95, name + ": refreshes show their own time after the gap (" + std::to_string(timeline) + ")");
        presenter.Stop();
        Check(!runtime.ordering_violation && !g_release_violation, name + ": calls stayed ordered");
    }
}

// Interpolating just in time, a real frame is needed from the refresh after
// the frame before it, for the frames between them. Not after a pause:
// nothing is generated across it, so the first frame after it is needed in
// its own refresh. Needed a refresh after the last frame before the pause,
// it ended that whole pause late, and counted against the lead.
void TestInterpolatePauseIsNotLate() {
    const std::string name = "interpolate pause";
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    std::unique_ptr<App> owned;
    App* app = nullptr;
    StartJit(presenter, gpu, FrameGenSynthesisMode::kInterpolate, FrameGenMultiplier::k2, app, runtime, owned);
    for (int i = 0; i < 3; ++i) app->Frame();
    RunWork(*app, 1000ms, kLightWork);
    Check(presenter.Status().threaded, name + ": presents from its own thread");
    // Longer than a pause is at any pace.
    SleepPrecise(std::chrono::steady_clock::now() + 1200ms);
    const FrameGenStatus before = presenter.Status();
    RunWork(*app, 1ms, kLightWork); // the first frame after the pause
    const FrameGenStatus after = presenter.Status();
    Check(after.late_cpu == before.late_cpu,
          name + ": the first frame after it is not late (" + std::to_string(after.late_cpu - before.late_cpu) +
              " counted)");
    Check(after.lead_slots <= before.lead_slots,
          name + ": ...and the lead does not step up (" + std::to_string(before.lead_slots) + " -> " +
              std::to_string(after.lead_slots) + ")");
    RunWork(*app, 300ms, kLightWork);
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, name + ": calls stayed ordered");
}

// Passing frames straight through captures nothing (Auto at full rate,
// Dynamic standing by); the first engaged frame is still captured at its
// release, so generation starts from captured history.
void TestCaptureOnlyWhileArmed() {
    {
        FrameGenPresenter presenter;
        GpuLog gpu;
        Runtime runtime;
        runtime.paced = true;
        StartThreaded(presenter, gpu, FrameGenMultiplier::kAuto);
        App app(presenter, runtime);
        const auto start = std::chrono::steady_clock::now();
        while (std::chrono::steady_clock::now() - start < 600ms) app.Frame();
        Check(presenter.Status().full_rate && gpu.captures == 0 && gpu.executes == 0,
              "armed: auto at full rate captures nothing (" + std::to_string(gpu.captures.load()) + ")");
        presenter.Stop();
    }
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    StartThreaded(presenter, gpu, FrameGenMultiplier::kDynamic);
    presenter.SetDynamicPolicy(SteadyDynamic());
    App app(presenter, runtime);
    RunTicks(app, 600ms, {1});
    Check(presenter.Status().standby && gpu.captures == 0 && gpu.executes == 0,
          "armed: dynamic standing by captures nothing (" + std::to_string(gpu.captures.load()) + ")");
    EngageDynamic(presenter, app, "armed");
    RunTicks(app, 300ms, {1, 2, 2});
    Check(gpu.captures > 0 && gpu.executes > 0 && gpu.execute_uncaptured == 0,
          "armed: engaged frames are captured at release, the first one included (" +
              std::to_string(gpu.execute_uncaptured.load()) + " generated from uncaptured images)");
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, "armed: calls stayed ordered");
}

// The lead a presenter thread learned is not the next one's: restarted, it
// starts from the game's latency again.
void TestLeadResetOnRestart() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    std::unique_ptr<App> owned;
    App* app = nullptr;
    StartJit(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::k2, app, runtime, owned);
    gpu.capture_lag = 40ms; // real frames reach the GPU history late: the lead grows
    for (int i = 0; i < 3; ++i) app->Frame();
    RunWork(*app, 500ms, kLightWork);
    const std::uint32_t grown = presenter.Status().lead_slots;
    Check(grown >= 4, "lead reset: the lead grew (" + std::to_string(grown) + ")");
    gpu.capture_lag = 0us;
    presenter.Toggle();
    for (int i = 0; i < 4; ++i) app->Frame();
    Check(!presenter.Status().threaded, "lead reset: toggled off, the presenter thread stopped");
    presenter.Toggle();
    RunWork(*app, 3000ms, kLightWork, [&](const XrFrameState&) { return presenter.Status().threaded; });
    RunWork(*app, 30ms, kLightWork);
    const std::uint32_t restarted = presenter.Status().lead_slots;
    Check(presenter.Status().threaded && restarted <= 2,
          "lead reset: the restarted presenter thread measures its lead afresh (" + std::to_string(grown) + " then " +
              std::to_string(restarted) + ")");
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, "lead reset: calls stayed ordered");
}

// The lead after a burst of hitches (DCS on Cold War Germany, 2026-10-09:
// 4-5 slots after each restart, 7-8 after minutes, the latency felt). A
// GPU-bound game (19 ms of GPU a frame, three frames queued at most, Dynamic
// engaged at its own ~52 fps) whose GPU slows to 45 ms a frame for a while
// (the hitches: the lead climbs), then back. Its frames reach the GPU
// history at the GPU's pace whatever the lead (an early frame is held until
// its slot, which delays the game's next one), so above Dynamic's cap they
// show little of the slack that takes a slot off; with probes
// (FrameGenLeadPolicy) the lead steps back down to the lowest lead that
// holds (a probe below it fails, and is tried again only rarely), costing a
// few late frames per probe.
struct LeadRun {
    std::uint32_t settled{0}; // before the hitches
    std::uint32_t peak{0};    // after them
    std::uint32_t final{0};   // a while after
    FrameGenStatus before;    // at the hitches' end
    FrameGenStatus after;     // at the end
};

LeadRun RunLeadAfterHitches(bool probes, bool hitch_events = false) {
    FrameGenPresenter presenter;
    GpuLog gpu;
    gpu.game_gpu = 19ms;
    gpu.frames_ahead = 3;
    Runtime runtime;
    runtime.paced = true;
    std::unique_ptr<App> owned;
    App* app = nullptr;
    StartJit(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::kDynamic, app, runtime, owned);
    FrameGenLeadPolicy policy;
    policy.probe_after = probes ? 250ms : 600s;
    policy.judge = 200ms;
    policy.explore_after = 700ms;
    policy.explore_max = 1400ms;
    // Without: the lead as it stepped before either (a step down for slack
    // judged as a probe skips the frames in flight across it, so it too
    // brings the lead back down here).
    policy.slack_hysteresis = probes;
    // These runs pin the rules as before 0.19.4 (frame by frame); the
    // hitch-event rules are run alongside (TestLeadStepsDownAfterHitches).
    policy.hitch_events = hitch_events;
    policy.ring_ceiling = false; // pins the lead policy's own moves; the ring ceiling has its own tests
    presenter.SetLeadPolicy(policy);
    app->before_release = [&] { gpu.GameFrame(); };
    for (int i = 0; i < 3; ++i) app->Frame();
    RunWork(*app, 3000ms, {6ms}, [&](const XrFrameState&) { return Engaged(presenter); });
    Check(Engaged(presenter), "lead probes: Dynamic engages for the GPU-bound game");
    RunWork(*app, 800ms, {6ms});
    LeadRun run;
    run.settled = presenter.Status().lead_slots;
    gpu.game_gpu = 45ms; // the hitches
    RunWork(*app, 600ms, {6ms});
    run.peak = presenter.Status().lead_slots;
    gpu.game_gpu = 19ms;
    run.before = presenter.Status();
    RunWork(*app, 3000ms, {6ms});
    run.after = presenter.Status();
    run.final = run.after.lead_slots;
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, "lead probes: calls stayed ordered");
    return run;
}

void TestLeadStepsDownAfterHitches() {
    const LeadRun held = RunLeadAfterHitches(false);
    const LeadRun probed = RunLeadAfterHitches(true);
    const LeadRun events = RunLeadAfterHitches(true, true);
    const auto late = [](const LeadRun& run) {
        return (run.after.late_cpu - run.before.late_cpu) + (run.after.late_gpu - run.before.late_gpu);
    };
    std::cerr << "  without probes or hysteresis: lead " << held.settled << " -> " << held.peak << " -> " << held.final
              << " (late " << late(held) << "); with probes: " << probed.settled << " -> " << probed.peak << " -> "
              << probed.final << " (floor " << probed.after.lead_floor << ", probes " << probed.after.lead_probes
              << ", failed " << probed.after.lead_probes_failed << ", late " << late(probed) << ")" << std::endl;
    std::cerr << "  with hitch events: " << events.settled << " -> " << events.peak << " -> " << events.final
              << " (floor " << events.after.lead_floor << ", probes " << events.after.lead_probes << ", failed "
              << events.after.lead_probes_failed << ", late " << late(events) << ")" << std::endl;
    Check(held.peak > held.settled && probed.peak > probed.settled, "lead probes: the hitches grow the lead");
    // Hitch events raise the lead of a game late frame after frame too,
    // but more slowly (a step per two hitch events, each 250 ms at least,
    // against the probes these runs make every 250 ms): this game had not
    // reached the lead it holds frame by frame (8) when the slow GPU came.
    // The lead rises to that, and no further.
    Check(events.final > events.settled && events.final <= probed.settled,
          "lead probes, hitch events: the lead rises to what the game holds, no higher (" +
              std::to_string(events.settled) + " -> " + std::to_string(events.peak) + " -> " +
              std::to_string(events.final) + "; frame by frame " + std::to_string(probed.settled) + ")");
    // Without probes the lead comes down only by slack: once the game's rate
    // is back, Dynamic's cap (4 refreshes per real frame) is 8 again, below
    // the peak, and the lead comes down with it; frames scored there show
    // slack. (Until 0.19.2 a lead above a lowered cap was never scored again,
    // so it stayed up.)
    Check(held.after.lead_probes == 0 && held.final <= 8,
          "lead probes: without probes the lead still comes down with the cap (" + std::to_string(held.settled) +
              " -> " + std::to_string(held.peak) + " -> " + std::to_string(held.final) + ")");
    Check(probed.after.lead_probes > probed.before.lead_probes && probed.final < probed.peak &&
              probed.final <= probed.settled,
          "lead probes: the lead steps back down after the hitches (" + std::to_string(probed.settled) + " -> " +
              std::to_string(probed.peak) + " -> " + std::to_string(probed.final) + ")");
    // The game's frames are late about as often whatever the lead (it is the
    // GPU's pace, not the lead, that makes them late): probing adds little.
    Check(late(probed) <= late(held) * 3 / 2 + 10,
          "lead probes: frames are late about as often with probes (" + std::to_string(late(probed)) + " vs " +
              std::to_string(late(held)) + ")");
}


// A game whose frames mostly fit a lead but a few in ten need one more
// refresh (DCS and MSFS 2024, 2026-10-09: the lead stepped 4 <-> 5 about
// once a second; every step down cost two late frames, each shown as a
// cover or a repeat). A lead that failed is retried only rarely.
struct LeadFlapRun {
    int changes{0};          // lead changes in the window
    std::uint64_t late{0};   // real frames late in the window
    double mean_lead{0.0};   // sampled each frame
    std::uint32_t floor{0};
    std::uint64_t undone{0}; // steps down undone by late frames
};

LeadFlapRun RunLeadFlap(bool hysteresis, bool hitch_events = false) {
    FrameGenPresenter presenter;
    GpuLog gpu;
    gpu.frames_ahead = 3;
    Runtime runtime;
    runtime.paced = true;
    std::unique_ptr<App> owned;
    App* app = nullptr;
    StartJit(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::kDynamic, app, runtime, owned);
    FrameGenLeadPolicy policy;
    policy.probe_after = 600s;
    policy.judge = 1000ms;
    policy.explore_after = 1500ms;
    policy.explore_max = 3000ms;
    policy.slack_hysteresis = hysteresis;
    // The rules as before 0.19.4, with and without hysteresis; then the
    // hitch-event rules (TestLeadDoesNotFlap).
    policy.hitch_events = hitch_events;
    policy.ring_ceiling = false; // pins the lead policy's own moves; the ring ceiling has its own tests
    presenter.SetLeadPolicy(policy);
    // GPU-bound near 50 fps, one frame in five a refresh longer.
    const std::vector<std::chrono::microseconds> pattern = {18ms, 18ms, 18ms, 18ms, 30ms};
    std::size_t n = 0;
    app->before_release = [&] {
        gpu.game_gpu = pattern[n++ % pattern.size()];
        gpu.GameFrame();
    };
    for (int i = 0; i < 3; ++i) app->Frame();
    RunWork(*app, 3000ms, {6ms}, [&](const XrFrameState&) { return Engaged(presenter); });
    Check(Engaged(presenter), "lead flapping: Dynamic engages for the GPU-bound game");
    RunWork(*app, 4000ms, {6ms});
    const FrameGenStatus before = presenter.Status();
    const bool trace = std::getenv("FG_TEST_LEAD_TRACE") != nullptr;
    const auto trace_start = std::chrono::steady_clock::now();
    LeadFlapRun run;
    std::uint32_t lead = before.lead_slots;
    double lead_sum = 0.0;
    int samples = 0;
    RunWork(*app, 6000ms, {6ms}, [&](const XrFrameState&) {
        const FrameGenStatus now = presenter.Status();
        lead_sum += now.lead_slots;
        ++samples;
        if (now.lead_slots != lead) {
            ++run.changes;
            lead = now.lead_slots;
            if (trace) {
                std::cerr << "    " << Seconds(std::chrono::steady_clock::now() - trace_start) << " s: lead " << lead
                          << " floor " << now.lead_floor << " undone " << now.lead_downs_undone << " late "
                          << now.late_cpu << "/" << now.late_gpu << std::endl;
            }
        }
        return false;
    });
    const FrameGenStatus after = presenter.Status();
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, "lead flapping: calls stayed ordered");
    run.late = (after.late_cpu - before.late_cpu) + (after.late_gpu - before.late_gpu);
    run.mean_lead = samples ? lead_sum / samples : 0.0;
    run.floor = after.lead_floor;
    run.undone = after.lead_downs_undone - before.lead_downs_undone;
    return run;
}

void TestLeadDoesNotFlap() {
    const LeadFlapRun flapping = RunLeadFlap(false);
    const LeadFlapRun held = RunLeadFlap(true);
    const LeadFlapRun events = RunLeadFlap(true, true);
    std::cerr << "  lead flapping without hysteresis: " << flapping.changes << " changes, " << flapping.late
              << " late in 6 s, mean lead " << flapping.mean_lead << "; with: " << held.changes << " changes ("
              << held.undone << " undone), " << held.late << " late, mean lead " << held.mean_lead << ", floor "
              << held.floor << std::endl;
    // Retried after 1.5 s, then every 3 s: two retries, each undone, in 6 s.
    Check(flapping.changes >= 8, "lead flapping: the game makes the lead flap without hysteresis (" +
                                     std::to_string(flapping.changes) + " changes in 6 s)");
    Check(held.changes <= 6 && held.changes * 3 <= flapping.changes * 2,
          "lead flapping: a lead that failed is retried only rarely (" + std::to_string(held.changes) + " vs " +
              std::to_string(flapping.changes) + " changes in 6 s)");
    Check(held.late < flapping.late, "lead flapping: fewer frames are late (" + std::to_string(held.late) + " vs " +
                                         std::to_string(flapping.late) + ")");
    Check(held.mean_lead <= flapping.mean_lead + 1.0,
          "lead flapping: the lead holds about where it flapped (" + std::to_string(held.mean_lead) + " vs " +
              std::to_string(flapping.mean_lead) + ")");
    // Hitch events: the slow frame of every five is one late frame at a
    // time, a refresh longer, frame after frame: the lead rises for it (the
    // game is truly short of time) and stays, without flapping.
    std::cerr << "  with hitch events: " << events.changes << " changes, " << events.late << " late, mean lead "
              << events.mean_lead << ", floor " << events.floor << std::endl;
    Check(events.changes <= 6 && events.late <= held.late + 10 && events.mean_lead <= held.mean_lead + 1.0,
          "lead flapping, hitch events: the lead holds without flapping (" + std::to_string(events.changes) +
              " changes, " + std::to_string(events.late) + " late, mean " + std::to_string(events.mean_lead) + ")");
}

// The lead over a run of a game whose GPU work per frame is `gpu(frame)`,
// with the rules as before 0.19.4 (frame by frame) or hitch events. Probes
// and explore waits are shortened about threefold from the defaults
// (FrameGenLeadPolicy); the hitch-event windows keep theirs.
struct LeadPatternRun {
    FrameGenStatus settled;  // at the end of the settling run
    FrameGenStatus after;    // at the end
    double mean_lead{0.0};   // over the measured run, sampled each frame
    std::uint32_t highest{0};
    std::uint32_t lowest{0};
    int changes{0};
    std::uint64_t late{0};   // real frames late in the measured run
};

struct LeadPattern {
    FrameGenSynthesisMode mode{FrameGenSynthesisMode::kInterpolate};
    FrameGenMultiplier multiplier{FrameGenMultiplier::k2};
    int end_offset_periods{0};
    std::chrono::milliseconds settle{4000};
    std::chrono::milliseconds measure{9000};
    std::function<std::chrono::microseconds(int)> gpu;
};

LeadPatternRun RunLeadPattern(const LeadPattern& pattern, bool hitch_events) {
    FrameGenPresenter presenter;
    GpuLog gpu;
    gpu.frames_ahead = 3;
    Runtime runtime;
    runtime.paced = true;
    std::unique_ptr<App> owned;
    App* app = nullptr;
    StartJit(presenter, gpu, pattern.mode, pattern.multiplier, app, runtime, owned);
    app->end_offset_periods = pattern.end_offset_periods;
    FrameGenLeadPolicy policy;
    policy.probe_after = 1500ms;
    policy.judge = 1000ms;
    policy.explore_after = 3000ms;
    policy.explore_max = 18000ms;
    policy.hitch_events = hitch_events;
    policy.ring_ceiling = false; // pins the lead policy's own moves; the ring ceiling has its own tests
    presenter.SetLeadPolicy(policy);
    int frame = 0;
    app->before_release = [&] {
        gpu.game_gpu = pattern.gpu(frame++);
        gpu.GameFrame();
    };
    for (int i = 0; i < 3; ++i) app->Frame();
    LeadPatternRun run;
    RunWork(*app, pattern.settle, {6ms});
    run.settled = presenter.Status();
    std::uint32_t lead = run.settled.lead_slots;
    run.highest = run.lowest = lead;
    double sum = 0.0;
    int samples = 0;
    RunWork(*app, pattern.measure, {6ms}, [&](const XrFrameState&) {
        const std::uint32_t now = presenter.Status().lead_slots;
        sum += now;
        ++samples;
        run.highest = std::max(run.highest, now);
        run.lowest = std::min(run.lowest, now);
        run.changes += now != lead ? 1 : 0;
        lead = now;
        return false;
    });
    run.after = presenter.Status();
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, "lead pattern: calls stayed ordered");
    run.mean_lead = samples ? sum / samples : 0.0;
    run.late = (run.after.late_cpu - run.settled.late_cpu) + (run.after.late_gpu - run.settled.late_gpu);
    return run;
}

std::string LeadPatternText(const LeadPatternRun& run) {
    return "lead " + std::to_string(run.settled.lead_slots) + " -> mean " + std::to_string(run.mean_lead) + " (" +
           std::to_string(run.lowest) + "-" + std::to_string(run.highest) + ", " + std::to_string(run.changes) +
           " changes, floor " + std::to_string(run.after.lead_floor) + "), " + std::to_string(run.late) + " late";
}

// DCS on Virtual Desktop (2026-10-20, 90 Hz, Interpolate): 0.5% of its real
// frames late, in bursts of two or three, its others with 30-60 ms to
// spare; the lead sat at 4-7 and the game was told a median 67 ms past the
// refresh picked for it. Every burst stepped the lead up (two late in the
// last ten frames), and back down took explore waits. With hitch events a
// burst is one event and raises nothing. (Bursts every 3 s here, at
// threefold shortened probes and waits.)
void TestLeadIgnoresRareHitchBursts() {
    LeadPattern pattern;
    pattern.gpu = [](int frame) { return frame % 135 < 3 ? std::chrono::microseconds(20000) : 8000us; };
    const LeadPatternRun legacy = RunLeadPattern(pattern, false);
    const LeadPatternRun events = RunLeadPattern(pattern, true);
    std::cerr << "  rare hitch bursts, frame by frame: " << LeadPatternText(legacy) << "; hitch events: "
              << LeadPatternText(events) << std::endl;
    // This stand-in game does not ratchet frame by frame as DCS did (its
    // spare time is all on the CPU, DCS's late frames were mostly its GPU
    // work not captured in time): what it shows is that the bursts raise
    // nothing, the lead sits no higher, and the cost is the burst frames
    // covered, not a lead held up for every frame.
    Check(events.mean_lead <= legacy.mean_lead + 0.25 && events.highest <= events.settled.lead_slots + 1,
          "rare hitch bursts: the bursts do not raise the lead (" + LeadPatternText(events) + " vs " +
              LeadPatternText(legacy) + ")");
    Check(events.changes <= 4, "rare hitch bursts: ...and it stays put (" + LeadPatternText(events) + ")");
    Check(events.late <= 30, "rare hitch bursts: ...with the burst frames covered, a few more (" +
                                 LeadPatternText(events) + ")");
}

// Star Citizen (2026-10-18, Virtual Desktop, fixed 2x Extrapolate): it ends
// its frames a period after its told time, and hitches about every 30 s; the
// lead stood at its cap of 8. A hitch no lead cures must not ratchet it.
// (A 150 ms frame every 3 s here.)
void TestLeadHitchesDoNotRatchet() {
    LeadPattern pattern;
    pattern.mode = FrameGenSynthesisMode::kExtrapolate;
    pattern.end_offset_periods = 1;
    pattern.gpu = [](int frame) { return frame > 0 && frame % 135 == 0 ? std::chrono::microseconds(150000) : 10000us; };
    const LeadPatternRun legacy = RunLeadPattern(pattern, false);
    const LeadPatternRun events = RunLeadPattern(pattern, true);
    std::cerr << "  hitch every 3 s, frame by frame: " << LeadPatternText(legacy) << "; hitch events: "
              << LeadPatternText(events) << std::endl;
    Check(events.highest <= events.settled.lead_slots + 1 && events.after.lead_slots <= events.settled.lead_slots,
          "hitches every 3 s: the lead does not ratchet (" + LeadPatternText(events) + ")");
    Check(events.mean_lead <= legacy.mean_lead + 0.25,
          "hitches every 3 s: no higher than frame by frame (" + LeadPatternText(events) + " vs " +
              LeadPatternText(legacy) + ")");
}

// A game truly short of GPU time: every fourth frame a refresh and more
// longer, late frame after frame. Hitch events still raise the lead for it,
// about as high as frame by frame, and its frames are no more often late.
void TestLeadRisesForFrequentLates() {
    LeadPattern pattern;
    pattern.gpu = [](int frame) { return frame % 4 == 3 ? std::chrono::microseconds(30000) : 14000us; };
    const LeadPatternRun legacy = RunLeadPattern(pattern, false);
    const LeadPatternRun events = RunLeadPattern(pattern, true);
    std::cerr << "  frequent lates, frame by frame: " << LeadPatternText(legacy) << "; hitch events: "
              << LeadPatternText(events) << std::endl;
    Check(events.mean_lead + 1.0 >= legacy.mean_lead,
          "frequent lates: hitch events raise the lead about as far (" + LeadPatternText(events) + " vs " +
              LeadPatternText(legacy) + ")");
    Check(events.late <= legacy.late * 3 / 2 + 20,
          "frequent lates: ...and frames are no more often late (" + LeadPatternText(events) + " vs " +
              LeadPatternText(legacy) + ")");
}

// A slow game (GPU-bound near 33 fps) that hitches every 0.6 s: each hitch
// makes a few of its frames late at the lowest lead known to hold. Taken as
// that lead no longer holding, each hitch raised it a refresh, and below it
// the lead is retried only every explore_after: the lead climbed a refresh
// per hitch and never came back down before the next, past what the kept
// real frames cover, so refreshes showed old frames unmoved until Dynamic
// stood down (Star Citizen on Pimax's runtime, 2026-10-13: 6 -> 7 -> 8 -> 9
// within a minute). A hitch no lead cures lifts that floor one refresh above
// the lowest lead a probe proved at most; between hitches the lead comes back
// down to it.
void TestLeadAfterRepeatedHitches() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    gpu.frames_ahead = 2;
    Runtime runtime;
    runtime.paced = true;
    std::unique_ptr<App> owned;
    App* app = nullptr;
    StartJit(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::kDynamic, app, runtime, owned);
    FrameGenLeadPolicy policy;
    policy.probe_after = 250ms;
    policy.judge = 200ms;
    policy.explore_after = 700ms;
    policy.explore_max = 1400ms;
    policy.ring_ceiling = false; // pins the lead policy's own moves; the ring ceiling has its own tests
    presenter.SetLeadPolicy(policy);
    bool hitches = false;
    int frames = 0;
    app->before_release = [&] {
        gpu.game_gpu = hitches && ++frames % 18 == 0 ? 150ms : 30ms;
        gpu.GameFrame();
    };
    for (int i = 0; i < 3; ++i) app->Frame();
    RunWork(*app, 3000ms, {6ms}, [&](const XrFrameState&) { return Engaged(presenter); });
    Check(Engaged(presenter), "repeated hitches: Dynamic engages for the slow game");
    // Probes find the lowest lead that holds.
    RunWork(*app, 3000ms, {6ms});
    const FrameGenStatus settled = presenter.Status();
    hitches = true;
    std::uint32_t highest = settled.lead_slots;
    std::uint32_t highest_floor = settled.lead_floor;
    std::uint64_t lead_sum = 0;
    std::uint64_t samples = 0;
    RunWork(*app, 6000ms, {6ms}, [&](const XrFrameState&) {
        const FrameGenStatus now = presenter.Status();
        highest = std::max(highest, now.lead_slots);
        highest_floor = std::max(highest_floor, now.lead_floor);
        lead_sum += now.lead_slots;
        ++samples;
        return false;
    });
    const FrameGenStatus after = presenter.Status();
    presenter.Stop();
    const double mean = samples ? static_cast<double>(lead_sum) / static_cast<double>(samples) : 0.0;
    std::cerr << "  repeated hitches: lead " << settled.lead_slots << " (floor " << settled.lead_floor << ") -> mean "
              << mean << ", highest " << highest << " (floor " << highest_floor << "), last " << after.lead_slots
              << " (floor " << after.lead_floor << "); ring exhausted +"
              << after.ring_exhausted - settled.ring_exhausted << ", stand-downs +"
              << after.dynamic_stand_downs - settled.dynamic_stand_downs << std::endl;
    Check(!runtime.ordering_violation && !g_release_violation, "repeated hitches: calls stayed ordered");
    Check(settled.lead_floor > 0, "repeated hitches: probes found the lowest lead that holds before the hitches");
    Check(highest_floor <= settled.lead_floor + 1,
          "repeated hitches: the hitches lift the lowest lead known to hold one refresh at most (" +
              std::to_string(settled.lead_floor) + " -> " + std::to_string(highest_floor) + ")");
    Check(mean <= static_cast<double>(settled.lead_floor) + 1.5,
          "repeated hitches: between hitches the lead comes back down (mean " + std::to_string(mean) + ", floor " +
              std::to_string(settled.lead_floor) + ")");
}

// Star Citizen at fixed 2x (Virtual Desktop, 2026-10-14): it ends its frames
// a period after the time it is told, and its GPU work fits a lead but not
// one less. Probes below that lead fail, each doubling the wait before the
// lead tries below it again. Returns once two have failed (the wait is then
// 4x explore_after).
FrameGenLeadPolicy ProvenLeadPolicy(std::chrono::milliseconds explore_max) {
    FrameGenLeadPolicy policy;
    policy.probe_after = 250ms;
    policy.judge = 200ms;
    policy.explore_after = 700ms;
    policy.explore_max = explore_max;
    // The floor a hitch raises is a rule of the frame-by-frame steps (as
    // before 0.19.4): with hitch events a lone hitch raises nothing
    // (TestLeadHitchesDoNotRatchet).
    policy.hitch_events = false;
    policy.ring_ceiling = false; // pins the lead policy's own moves; the ring ceiling has its own tests
    return policy;
}

std::uint64_t LeadProbesUndone(const FrameGenStatus& status) {
    return status.lead_probes_failed + status.lead_downs_undone;
}

FrameGenStatus FailProbesBelowProvenLead(FrameGenPresenter& presenter, App& app, const std::string& name) {
    for (int i = 0; i < 3; ++i) app.Frame();
    RunWork(app, 8000ms, {6ms}, [&](const XrFrameState&) { return LeadProbesUndone(presenter.Status()) >= 2; });
    const FrameGenStatus settled = presenter.Status();
    Check(settled.threaded && LeadProbesUndone(settled) >= 2 && settled.lead_floor >= 2 &&
              settled.lead_slots == settled.lead_floor,
          name + ": probes below the lowest lead that holds fail (lead " + std::to_string(settled.lead_slots) +
              ", floor " + std::to_string(settled.lead_floor) + ", " + std::to_string(LeadProbesUndone(settled)) +
              " undone)");
    return settled;
}

// A hitch makes two frames late at the lowest lead a probe proved, which
// raises the floor a refresh above it. The way back waited as long as a try
// below the proven lead, doubled by each that failed there: the lead stayed
// a refresh up with frames to spare for most of a minute (Star Citizen on
// Virtual Desktop, 2026-10-14: lead 3 for about 56 s where 2 was proven,
// after two failed probes to 1). The proven lead is tried again after
// explore_after; below it the doubled wait still holds.
void TestHitchReturnsToProvenLead() {
    const std::string name = "hitch at the proven lead";
    FrameGenPresenter presenter;
    GpuLog gpu;
    gpu.frames_ahead = 2;
    Runtime runtime;
    runtime.paced = true;
    std::unique_ptr<App> owned;
    App* app = nullptr;
    StartJit(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::k2, app, runtime, owned);
    app->end_offset_periods = 1;
    const FrameGenLeadPolicy policy = ProvenLeadPolicy(2800ms);
    presenter.SetLeadPolicy(policy);
    bool spike = false;
    app->before_release = [&] {
        gpu.game_gpu = spike ? 150ms : 10ms;
        spike = false;
        gpu.GameFrame();
    };
    const FrameGenStatus settled = FailProbesBelowProvenLead(presenter, *app, name);
    const std::uint32_t proven = settled.lead_floor;
    // One frame's GPU work takes 150 ms.
    spike = true;
    RunWork(*app, 2000ms, {6ms}, [&](const XrFrameState&) { return presenter.Status().lead_slots > proven; });
    const auto raised_at = std::chrono::steady_clock::now();
    const FrameGenStatus raised = presenter.Status();
    RunWork(*app, policy.explore_max + 1000ms, {6ms},
            [&](const XrFrameState&) { return presenter.Status().lead_slots <= proven; });
    const auto back = std::chrono::steady_clock::now() - raised_at;
    const FrameGenStatus returned = presenter.Status();
    std::uint32_t lowest = returned.lead_slots;
    RunWork(*app, 2000ms, {6ms}, [&](const XrFrameState&) {
        lowest = std::min(lowest, presenter.Status().lead_slots);
        return false;
    });
    const FrameGenStatus after = presenter.Status();
    presenter.Stop();
    std::cerr << "  " << name << ": lead " << proven << " (" << LeadProbesUndone(settled)
              << " probes below undone) -> " << raised.lead_slots << " (floor " << raised.lead_floor << ") -> "
              << returned.lead_slots << " after " << Seconds(back) << " s, then lowest " << lowest << " (floor "
              << after.lead_floor << ")" << std::endl;
    Check(!runtime.ordering_violation && !g_release_violation, name + ": calls stayed ordered");
    Check(raised.lead_slots > proven && raised.lead_floor == proven + 1,
          name + ": the hitch raises the lead and its floor a refresh (lead " + std::to_string(raised.lead_slots) +
              ", floor " + std::to_string(raised.lead_floor) + ")");
    Check(returned.lead_slots == proven && back <= policy.explore_after + policy.judge + 600ms,
          name + ": the lead is back at the proven lead after explore_after (" + std::to_string(Seconds(back)) +
              " s)");
    Check(lowest == proven && after.lead_floor == proven,
          name + ": below the proven lead the doubled wait still holds (lowest " + std::to_string(lowest) +
              ", floor " + std::to_string(after.lead_floor) + ")");
}

// As TestHitchReturnsToProvenLead, but the game is slower from the hitch on
// and needs the raised lead: the probes back to the proven lead fail, each
// doubling the wait before the next. Retried every explore_after, each try
// would cost two late frames. Between them the raised floor holds and rises
// no further. (A higher explore_max: the waits double within the 7 s.)
void TestRaisedFloorProbesBackOff() {
    const std::string name = "raised floor";
    FrameGenPresenter presenter;
    GpuLog gpu;
    gpu.frames_ahead = 2;
    Runtime runtime;
    runtime.paced = true;
    std::unique_ptr<App> owned;
    App* app = nullptr;
    StartJit(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::k2, app, runtime, owned);
    app->end_offset_periods = 1;
    const FrameGenLeadPolicy policy = ProvenLeadPolicy(5600ms);
    presenter.SetLeadPolicy(policy);
    bool spike = false;
    bool slower = false;
    app->before_release = [&] {
        gpu.game_gpu = spike ? 150ms : slower ? 18ms : 10ms;
        spike = false;
        gpu.GameFrame();
    };
    const FrameGenStatus settled = FailProbesBelowProvenLead(presenter, *app, name);
    const std::uint32_t proven = settled.lead_floor;
    spike = slower = true;
    const auto slowed = std::chrono::steady_clock::now();
    // From the first failed probe back on: the floor stays a refresh up, and
    // the lead with it but for the probes back.
    bool held = true;
    std::uint64_t undone = LeadProbesUndone(settled);
    std::vector<double> failed_at; // seconds after the slowdown
    RunWork(*app, 7000ms, {6ms}, [&](const XrFrameState&) {
        const FrameGenStatus now = presenter.Status();
        if (LeadProbesUndone(now) > undone) {
            undone = LeadProbesUndone(now);
            failed_at.push_back(Seconds(std::chrono::steady_clock::now() - slowed));
        }
        if (!failed_at.empty()) {
            held = held && now.lead_floor == proven + 1 &&
                   (now.lead_slots == proven + 1 || now.lead_slots == proven);
        }
        return false;
    });
    const FrameGenStatus after = presenter.Status();
    presenter.Stop();
    std::string times;
    for (const double at : failed_at) times += (times.empty() ? "" : ", ") + std::to_string(at);
    std::cerr << "  " << name << ": lead " << proven << " -> " << after.lead_slots << " (floor " << after.lead_floor
              << "), " << failed_at.size() << " probes back undone in 7 s (at " << times << " s), late +"
              << (after.late_cpu - settled.late_cpu) + (after.late_gpu - settled.late_gpu) << std::endl;
    Check(!runtime.ordering_violation && !g_release_violation, name + ": calls stayed ordered");
    Check(failed_at.size() >= 2 && failed_at.size() <= 3,
          name + ": the probes back to the proven lead fail, fewer than one each explore_after (" +
              std::to_string(failed_at.size()) + " in 7 s, at " + times + " s)");
    // Each failure doubles the wait before the next probe back, from
    // 2x explore_after; the probe back still comes.
    for (std::size_t i = 1; i < failed_at.size(); ++i) {
        const double wait = Seconds(policy.explore_after) * static_cast<double>(2u << (i - 1));
        const double gap = failed_at[i] - failed_at[i - 1];
        Check(gap >= wait - 0.15 && gap <= wait + Seconds(policy.judge) + 0.6,
              name + ": probe back " + std::to_string(i + 1) + " after the doubled wait (" + std::to_string(gap) +
                  " s, the wait " + std::to_string(wait) + " s)");
    }
    Check(held && after.lead_floor == proven + 1 && after.lead_slots == proven + 1,
          name + ": between them the lead and its floor stay a refresh up (lead " +
              std::to_string(after.lead_slots) + ", floor " + std::to_string(after.lead_floor) + ")");
}

// A hitch no lead cures can come just as the lead tries the proven lead again
// after the hitch before it, and undo that probe back though the proven lead
// still holds (Star Citizen hitches about every half minute, irregularly; the
// probe back comes 10 s after each and is judged for 3 s). Taken as proving
// the raised lead, that probe's failure doubled the wait from the failures
// below the proven lead, and every later return to the raised lead kept it:
// with hitches more often than that wait the lead stayed a refresh up, and the
// next such coincidence lifted it one more. A failed probe back doubles only
// the wait before the next probe back; the proven lead and the wait below it
// stay.
void TestHitchDuringProbeBack() {
    const std::string name = "hitch during the probe back";
    FrameGenPresenter presenter;
    GpuLog gpu;
    gpu.frames_ahead = 2;
    Runtime runtime;
    runtime.paced = true;
    std::unique_ptr<App> owned;
    App* app = nullptr;
    StartJit(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::k2, app, runtime, owned);
    app->end_offset_periods = 1;
    const FrameGenLeadPolicy policy = ProvenLeadPolicy(5600ms);
    presenter.SetLeadPolicy(policy);
    bool spike = false;
    app->before_release = [&] {
        gpu.game_gpu = spike ? 150ms : 10ms;
        spike = false;
        gpu.GameFrame();
    };
    const FrameGenStatus settled = FailProbesBelowProvenLead(presenter, *app, name);
    const std::uint32_t proven = settled.lead_floor;
    std::uint32_t highest_floor = settled.lead_floor;
    const auto sample = [&] {
        const FrameGenStatus now = presenter.Status();
        highest_floor = std::max(highest_floor, now.lead_floor);
        return now;
    };
    // A hitch raises the lead a refresh...
    spike = true;
    RunWork(*app, 2000ms, {6ms}, [&](const XrFrameState&) { return sample().lead_slots > proven; });
    const FrameGenStatus raised = presenter.Status();
    // ...the next comes as the lead tries the proven lead again...
    RunWork(*app, policy.explore_after + 1000ms, {6ms},
            [&](const XrFrameState&) { return sample().lead_slots <= proven; });
    const FrameGenStatus probing = presenter.Status();
    spike = true;
    RunWork(*app, 2000ms, {6ms},
            [&](const XrFrameState&) { return LeadProbesUndone(sample()) > LeadProbesUndone(probing); });
    const FrameGenStatus failed = presenter.Status();
    // ...and one more right after it.
    spike = true;
    RunWork(*app, 2000ms, {6ms}, [&](const XrFrameState&) { return sample().lead_slots > failed.lead_slots; });
    const auto third_at = std::chrono::steady_clock::now();
    const FrameGenStatus third = presenter.Status();
    // Then none: back at the proven lead, and below it the wait from the
    // failures there still holds.
    RunWork(*app, policy.explore_max + 1000ms, {6ms},
            [&](const XrFrameState&) { return sample().lead_slots <= proven; });
    const auto back = std::chrono::steady_clock::now() - third_at;
    const FrameGenStatus returned = presenter.Status();
    std::uint32_t lowest = returned.lead_slots;
    RunWork(*app, 2000ms, {6ms}, [&](const XrFrameState&) {
        lowest = std::min(lowest, sample().lead_slots);
        return false;
    });
    const FrameGenStatus after = presenter.Status();
    presenter.Stop();
    std::cerr << "  " << name << ": lead " << proven << " -> " << raised.lead_slots << ", probe back to "
              << probing.lead_slots << " undone -> " << failed.lead_slots << " (floor " << failed.lead_floor
              << "), hitch -> " << third.lead_slots << " (floor " << third.lead_floor << "), highest floor "
              << highest_floor << ", back at " << returned.lead_slots << " after " << Seconds(back)
              << " s, then lowest " << lowest << " (floor " << after.lead_floor << ")" << std::endl;
    Check(!runtime.ordering_violation && !g_release_violation, name + ": calls stayed ordered");
    Check(raised.lead_slots == proven + 1 && probing.lead_slots == proven &&
              LeadProbesUndone(failed) == LeadProbesUndone(probing) + 1 && failed.lead_slots == proven + 1,
          name + ": the second hitch undoes the probe back (lead " + std::to_string(raised.lead_slots) + " -> " +
              std::to_string(probing.lead_slots) + " -> " + std::to_string(failed.lead_slots) + ")");
    Check(third.lead_slots > proven + 1, name + ": the third raises the lead again (" +
                                             std::to_string(third.lead_slots) + ")");
    Check(highest_floor <= proven + 1, name + ": the floor rises a refresh above the proven lead at most (" +
                                           std::to_string(proven) + " -> " + std::to_string(highest_floor) + ")");
    Check(returned.lead_slots == proven && back <= policy.probe_after + 2 * policy.explore_after + policy.judge + 600ms,
          name + ": the lead is back at the proven lead after the doubled wait before a probe back (" +
              std::to_string(Seconds(back)) + " s)");
    Check(lowest == proven && after.lead_floor == proven,
          name + ": below the proven lead the wait from the failures there holds (lowest " + std::to_string(lowest) +
              ", floor " + std::to_string(after.lead_floor) + ")");
}

// Dynamic caps the lead at 4 refreshes per real frame, its refreshes per real
// frame rounded (2-4): 8, 12 or 16. A lead raised past a cap that then drops
// (the game speeding up) was told to the game as the cap, matched no frame's,
// and so was never scored again: it stayed above the cap until a probe, and
// raises at the cap were counted though nothing moved (DCS 231933 and 220716,
// 0.19.1: leadSlots=9 while the game was told 8; +54/-0 at the cap).
void TestLeadFollowsLoweredCap() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    std::unique_ptr<App> owned;
    App* app = nullptr;
    StartJit(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::kDynamic, app, runtime, owned);
    FrameGenLeadPolicy policy;
    policy.probe_after = 600s; // no probes: only scored frames move the lead
    policy.ring_ceiling = false; // pins the lead policy's own moves; the ring ceiling has its own tests
    presenter.SetLeadPolicy(policy);
    for (int i = 0; i < 3; ++i) app->Frame();
    // A game at a third of the refresh rate (cap 12), its frames reaching the
    // GPU history late: the lead climbs past 8.
    RunTicks(*app, 3000ms, {3}, [&](const XrFrameState&) { return Engaged(presenter); });
    Check(Engaged(presenter), "lowered cap: Dynamic engages");
    gpu.capture_lag = 100ms;
    RunTicks(*app, 4000ms, {3}, [&](const XrFrameState&) { return presenter.Status().lead_slots > 9; });
    const FrameGenStatus raised = presenter.Status();
    gpu.capture_lag = 0us;
    Check(raised.lead_slots > 8, "lowered cap: the lead climbs past 8 (" + std::to_string(raised.lead_slots) + ")");
    // At 1.5 refreshes a frame the cap is 8.
    RunTicks(*app, 2500ms, {1, 2});
    const FrameGenStatus after = presenter.Status();
    presenter.Stop();
    std::cerr << "  lowered cap: lead " << raised.lead_slots << " -> " << after.lead_slots << " (floor "
              << after.lead_floor << "), moves +" << after.lead_ups << "/-" << after.lead_downs << std::endl;
    Check(!runtime.ordering_violation && !g_release_violation, "lowered cap: calls stayed ordered");
    Check(after.lead_slots <= 8 && after.lead_floor <= 8,
          "lowered cap: the lead comes down with the cap (" + std::to_string(raised.lead_slots) + " -> " +
              std::to_string(after.lead_slots) + ", floor " + std::to_string(after.lead_floor) + ")");
}

// Refreshes the presenter thread misses (Varjo's runtime under a GPU-bound
// DCS, 2026-10-14: about one in ten) pass over the real frames made for them
// when the next real frame is a refresh behind: those frames came in time,
// and no lead cures a refresh nobody wrote. Scored late, two in ten raised
// the lead a refresh each time, and it sat at its cap (4 per real frame, 89
// ms) all flight: leadMoves=+100/-0 every 30 s, with no frame late on the
// CPU or the GPU.
void TestPassedOverFramesKeepLead() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    std::unique_ptr<App> owned;
    App* app = nullptr;
    StartJit(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::kDynamic, app, runtime, owned);
    // GPU-bound at ~70 fps (real frames a refresh or two apart), so its frames
    // never show the slack that takes a refresh off the lead; no probes.
    gpu.game_gpu = 14ms;
    gpu.frames_ahead = 3;
    FrameGenLeadPolicy policy;
    policy.probe_after = 600s;
    policy.ring_ceiling = false; // pins the lead policy's own moves; the ring ceiling has its own tests
    presenter.SetLeadPolicy(policy);
    app->before_release = [&] { gpu.GameFrame(); };
    const std::vector<std::chrono::microseconds> work{6ms};
    for (int i = 0; i < 3; ++i) app->Frame();
    RunWork(*app, 3000ms, work, [&](const XrFrameState&) { return Engaged(presenter); });
    Check(Engaged(presenter), "passed over: Dynamic engages");
    RunWork(*app, 1000ms, work);
    const FrameGenStatus settled = presenter.Status();
    runtime.miss_every = 9;
    std::uint32_t highest = settled.lead_slots;
    RunWork(*app, 3000ms, work, [&](const XrFrameState&) {
        highest = std::max(highest, presenter.Status().lead_slots);
        return false;
    });
    runtime.miss_every = 0;
    const FrameGenStatus after = presenter.Status();
    presenter.Stop();
    std::cerr << "  passed over: lead " << settled.lead_slots << " -> highest " << highest << ", last "
              << after.lead_slots << " (cap " << 4 * 2 << "); moves +" << after.lead_ups - settled.lead_ups << "/-"
              << after.lead_downs - settled.lead_downs << ", late " << after.late_cpu - settled.late_cpu << "/"
              << after.late_gpu - settled.late_gpu << std::endl;
    Check(!runtime.ordering_violation && !g_release_violation, "passed over: calls stayed ordered");
    Check(Engaged(presenter) || after.threaded, "passed over: stays engaged");
    Check(highest <= settled.lead_slots + 1 && after.lead_slots < 8,
          "passed over: missed refreshes do not raise the lead (" + std::to_string(settled.lead_slots) + " -> " +
              std::to_string(highest) + ", last " + std::to_string(after.lead_slots) + ")");
}

// Frames with no projection (a loading screen or a menu: nothing to generate
// from) say nothing about the lead the game's frames need. Scored, late ones
// raised it a refresh every two, to its cap: Star Citizen on Virtual Desktop
// (2026-10-14) showed a cylinder layer alone for 93 s, the lead went from 2
// to 8 and stayed at 7-8 for 12 s of play, and the game predicted its poses
// 152 ms ahead (about 65 ms without Frame Generation). The lead holds across
// them. The game ends its frames a period after the time it is told, as Star
// Citizen does, and renders for that time. Just in time, then with frames
// written after each real frame.
void TestLoadingFramesDoNotRaiseLead() {
    const std::string name =
        std::string("loading frames keep the lead") + (g_jit ? "" : ", written after each real frame");
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    std::unique_ptr<App> owned;
    App* app = nullptr;
    if (g_jit) {
        StartJit(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::k2, app, runtime, owned);
    } else {
        StartThreaded(presenter, gpu, FrameGenMultiplier::k2);
        owned = std::make_unique<App>(presenter, runtime);
        app = owned.get();
    }
    app->end_offset_periods = 1;
    for (int i = 0; i < 3; ++i) app->Frame();
    RunWork(*app, 2000ms, kLightWork);
    const FrameGenStatus settled = presenter.Status();
    Check(settled.threaded, name + ": the presenter thread runs");
    // Each loading frame ends three refreshes after its own refresh was due.
    std::uint32_t peak = settled.lead_slots;
    app->before_begin = [&] {
        const std::uint32_t lead = presenter.Status().lead_slots;
        peak = std::max(peak, lead);
        SleepPrecise(std::chrono::steady_clock::now() + std::chrono::nanoseconds((lead + 3) * kPeriod));
    };
    const auto loading = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() - loading < 1500ms) app->Frame(false);
    app->before_begin = nullptr;
    const FrameGenStatus loaded = presenter.Status();
    // The game's frames again: the lead each is told, and how far past the
    // runtime's newest display time it renders (in refreshes).
    std::uint32_t lead = 0;
    double horizon = 0.0;
    for (int i = 0; i < 20; ++i) {
        const XrFrameState state = app->Wait();
        {
            std::scoped_lock lock(g_xr_mutex);
            const XrTime rendered_for =
                state.predictedDisplayTime + state.predictedDisplayPeriod * app->end_offset_periods;
            horizon = std::max(horizon, static_cast<double>(rendered_for - runtime.clock_floor) /
                                            static_cast<double>(kPeriod));
        }
        lead = std::max(lead, presenter.Status().lead_slots);
        app->Begin();
        SleepPrecise(std::chrono::steady_clock::now() + kLightWork[0]);
        app->Release();
        Check(XR_SUCCEEDED(app->End(state.predictedDisplayTime)), name + ": end");
    }
    presenter.Stop();
    std::cerr << "  " << name << ": lead " << settled.lead_slots << " -> " << peak << " loading ("
              << loaded.late_cpu - settled.late_cpu << " late) -> " << lead << " after, horizon " << horizon
              << " refreshes" << std::endl;
    Check(!runtime.ordering_violation && !g_release_violation, name + ": calls stayed ordered");
    Check(loaded.late_cpu - settled.late_cpu >= 8, name + ": the loading frames came late");
    Check(lead <= settled.lead_slots + 1, name + ": loading frames do not raise the lead (" +
                                              std::to_string(settled.lead_slots) + " -> " + std::to_string(peak) +
                                              " loading, " + std::to_string(lead) + " after)");
    Check(horizon <= settled.lead_slots + 1.0,
          name + ": the game renders no further ahead after loading (" + std::to_string(horizon) + " refreshes, lead " +
              std::to_string(settled.lead_slots) + ")");
}

// A game showing its last frame (stalled): its exact copy is written once,
// then the runtime shows the output images' newest again each refresh.
void TestSkipIdenticalExactCopies() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    std::unique_ptr<App> owned;
    App* app = nullptr;
    StartJit(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::k2, app, runtime, owned);
    app->eye_speed = 0.5;
    for (int i = 0; i < 3; ++i) app->Frame();
    RunWork(*app, 400ms, kLightWork);
    const FrameGenStatus before = presenter.Status();
    const std::size_t first = runtime.Submissions();
    std::size_t syntheses_before = 0;
    {
        std::scoped_lock lock(gpu.syntheses_mutex);
        syntheses_before = gpu.syntheses.size();
    }
    const auto start = std::chrono::steady_clock::now();
    SleepPrecise(start + 300ms);
    const double elapsed = Seconds(std::chrono::steady_clock::now() - start);
    const FrameGenStatus stalled = presenter.Status();
    int exact = 0, moved = 0;
    {
        std::scoped_lock lock(gpu.syntheses_mutex);
        for (std::size_t i = syntheses_before; i < gpu.syntheses.size(); ++i) {
            const GpuLog::Synthesis& entry = gpu.syntheses[i];
            const bool copy = entry.mode == FrameGenSynthesisMode::kExtrapolate ? entry.fraction <= 0.0f : entry.fraction >= 1.0f;
            (copy ? exact : moved) += 1;
        }
    }
    const double refresh = 1e9 / static_cast<double>(kPeriod);
    const std::size_t refreshes = runtime.Submissions() - first;
    Check(static_cast<double>(refreshes) / elapsed > refresh * 0.85, "skip copies: every refresh still gets a frame");
    // Moved: the frame before up to the last one's refresh, then the last
    // one for four of its intervals (two refreshes each).
    Check(exact <= 2 && moved <= static_cast<int>(before.lead_slots) + 8 + 1,
          "skip copies: the stalled frame's exact copy is written once (" +
                                        std::to_string(exact) + " exact, " + std::to_string(moved) + " moved)");
    Check(stalled.copies_skipped - before.copies_skipped >= refreshes / 2,
          "skip copies: the refreshes after it repeat the outputs' images (" +
              std::to_string(stalled.copies_skipped - before.copies_skipped) + " of " + std::to_string(refreshes) + ")");
    // Generated frames count once, when first shown: the frame before moved
    // on up to the last one's refresh, then the last one at half and a whole
    // interval (held there until the pause limit, not counted again).
    Check(stalled.generated - before.generated <= before.lead_slots + 2,
          "skip copies: repeated frames are not counted as generated (" +
              std::to_string(stalled.generated - before.generated) + ", lead " + std::to_string(before.lead_slots) + ")");
    const auto log = runtime.Snapshot();
    Check(!IsAppImage(log.back().swapchains), "skip copies: the stalled refreshes show Frame Generation's images");
    for (int i = 0; i < 3; ++i) app->Frame();
    Check(runtime.mismatched_images == 0, "skip copies: every image shown was written for its views");
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, "skip copies: calls stayed ordered");
}

// Summaries every window: window averages and deltas, session totals in
// parentheses, standing-by time, the Dynamic state; the windows add up to
// what Status reports.
void TestTelemetryWindows() {
    const std::filesystem::path directory =
        std::filesystem::temp_directory_path() / ("vectorxr-presenter-tests-" + std::to_string(GetCurrentProcessId()));
    std::error_code ignored;
    std::filesystem::remove_all(directory, ignored);
    auto logger = std::make_unique<Logger>();
    logger->Initialize(directory / "telemetry.log");
    FrameGenPresenter presenter;
    GpuLog gpu;
    gpu.threaded = gpu.jit = true;
    Runtime runtime;
    runtime.paced = true;
    FrameGenResolvedSettings settings;
    settings.enabled = true;
    settings.synthesis_mode = FrameGenSynthesisMode::kExtrapolate;
    settings.multiplier = FrameGenMultiplier::kDynamic;
    presenter.Configure(settings);
    presenter.SetEngagementPolicy(3, 0ms);
    presenter.SetDynamicPolicy(QuickDynamic());
    presenter.SetSummaryInterval(300ms);
    presenter.Start(kSession, nullptr, Dispatch(), logger.get(), nullptr,
                    [&](const void*, std::string&) { return std::make_unique<FakeGpu>(&gpu); });
    presenter.TrackSwapchain(kLeft, kFormat, 1, kAppUsage);
    presenter.TrackSwapchain(kRight, kFormat, 1, kAppUsage);
    {
        std::scoped_lock lock(g_xr_mutex);
        g_creates = 0;
        g_destroyed.clear();
        g_wait_timeouts = 0;
        g_release_violation = false;
    }
    App app(presenter, runtime);
    for (auto& view : app.views) view.next = nullptr;
    const auto start = std::chrono::steady_clock::now();
    EngageDynamic(presenter, app, "telemetry");
    const double standing_by = Seconds(std::chrono::steady_clock::now() - start);
    RunTicks(app, 1300ms, {1, 2, 2});
    const FrameGenStatus status = presenter.Status();
    presenter.Stop();
    const std::filesystem::path path = logger->ActiveLogPath();
    logger.reset(); // flushed
    std::ifstream file(path);
    std::vector<std::string> threaded, inline_lines;
    for (std::string line; std::getline(file, line);) {
        // Presenter-thread summaries, and those of frames passed straight
        // through (standing by, or the frame that engaged).
        if (line.find("Frame Generation: multiplier=dynamic") != std::string::npos) threaded.push_back(line);
        if (line.find("Frame Generation: multiplier=") != std::string::npos && line.find("threaded=0") != std::string::npos) {
            inline_lines.push_back(line);
        }
    }
    file.close();
    std::filesystem::remove_all(directory, ignored);
    Check(threaded.size() >= 3, "telemetry: summaries every window while engaged (" + std::to_string(threaded.size()) + ")");
    Check(!inline_lines.empty(), "telemetry: summaries while standing by");
    for (const char* field : {"appFps=", "outputFps=", "distinctFps=", "standbyS=", "generated=+", "copiesSkipped=",
                              "lateReal=", "gpuWaits=", "captureDoneMs=", "analysisMs=", "measureLagMs=", "ofaMs=",
                              "gpuStartMs=", "gpuDoneMs=", "endCallMs=", "runtimeEndMs=", "synthLockMs=", "unwritten=",
                              "unready=", "pauses=",
                              "leadSlots=", "leadFloor=", "leadMoves=+", "leadProbes=", "leadUndone=",
                              "dynamic=engaged (the game ran at"}) {
        Check(threaded.back().find(field) != std::string::npos,
              std::string("telemetry: the summary has ") + field + " (" + threaded.back() + ")");
    }
    auto number = [](const std::string& line, const std::string& key) {
        const std::size_t at = line.find(key);
        Check(at != std::string::npos, "telemetry: " + key + " in " + line);
        return std::stod(line.substr(at + key.size()));
    };
    double generated = 0.0, skipped = 0.0, standby = 0.0;
    std::string standby_windows;
    for (const std::string& line : threaded) {
        generated += number(line, "generated=+");
        skipped += number(line, "copiesSkipped=");
        standby += number(line, "standbyS=");
        standby_windows += " " + std::to_string(number(line, "standbyS="));
    }
    for (const std::string& line : inline_lines) {
        standby += number(line, "standbyS=");
        standby_windows += " inline " + std::to_string(number(line, "standbyS="));
    }
    // The session's first window starts with it (it had no start: rates 0.0).
    Check(number(inline_lines.front(), "appFps=") > 0.0,
          "telemetry: the first summary's rates cover its window (" + inline_lines.front() + ")");
    const std::string& last = threaded.back();
    // "generated=+N (M)": the window's, then the session's.
    const std::size_t generated_at = last.find("generated=+");
    const std::size_t total_at = last.find(" (", generated_at);
    Check(total_at != std::string::npos, "telemetry: the session's generated frames follow the window's");
    const double total = std::stod(last.substr(total_at + 2));
    Check(generated == total && total <= static_cast<double>(status.generated) && total > 0.0,
          "telemetry: the windows' generated frames add up to the session's (" + std::to_string(generated) + " of " +
              std::to_string(total) + ", status " + std::to_string(status.generated) + ")");
    Check(skipped <= static_cast<double>(status.copies_skipped), "telemetry: copies skipped mirror Status");
    Check(standby > 0.2 && standby <= standing_by + 0.1,
          "telemetry: standing-by time is reported (" + std::to_string(standby) + " of " + std::to_string(standing_by) +
              " s:" + standby_windows + ")");
    const double app_fps = number(last, "appFps=");
    // Engaged at its own rate: {1, 2, 2} refreshes of work run unquantized
    // (a refresh, then 1.7 twice: 60.6 fps).
    Check(app_fps > 52.0 && app_fps < 70.0, "telemetry: appFps is the window's average (" + std::to_string(app_fps) + ")");
    Check(!status.dynamic_reason.empty() && last.find(status.dynamic_reason) != std::string::npos,
          "telemetry: the summary carries Status's dynamic reason");
    Check(!runtime.ordering_violation && !g_release_violation, "telemetry: calls stayed ordered");
}

// A game GPU-bound at 1.05x two refreshes, its waits held for its GPU: the
// cadence counts from where it released each wait, so real frames stay at
// the GPU's own pace (2.1 refreshes), not a refresh later each time a GPU
// wait crosses one.
void TestGpuWaitKeepsCadence() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    gpu.game_gpu = std::chrono::microseconds(2 * kPeriod * 105 / 100 / 1000);
    gpu.frames_ahead = 4;
    Runtime runtime;
    runtime.paced = true;
    std::unique_ptr<App> owned;
    App* app = nullptr;
    _putenv_s("VECTORXR_FRAMEGEN_GPU_AHEAD", "always");
    StartJit(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::kDynamic, app, runtime, owned);
    _putenv_s("VECTORXR_FRAMEGEN_GPU_AHEAD", "");
    app->before_release = [&] { gpu.GameFrame(); };
    EngageDynamic(presenter, *app, "gpu cadence");
    RunTicks(*app, 400ms, {1});
    std::vector<XrTime> predicted;
    RunTicks(*app, 1200ms, {1}, [&](const XrFrameState& state) {
        predicted.push_back(state.predictedDisplayTime);
        return false;
    });
    Check(predicted.size() > 20, "gpu cadence: frames ran");
    const double mean = static_cast<double>(predicted.back() - predicted.front()) /
                        static_cast<double>(predicted.size() - 1) / static_cast<double>(kPeriod);
    const FrameGenStatus status = presenter.Status();
    Check(status.gpu_waits > 0, "gpu cadence: the game's waits are held for its GPU");
    Check(mean >= 1.95 && mean <= 2.2, "gpu cadence: real frames come every " + std::to_string(mean) + " refreshes");
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, "gpu cadence: calls stayed ordered");
}

// Extrapolating, motion is needed a refresh after the real frame's own (its
// exact copy needs only its capture): analyses ending within that refresh
// are on time, and the guard's (d) never stands down for them.
void TestExtrapolateMeasureLagIsOnTime() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    std::unique_ptr<App> owned;
    App* app = nullptr;
    StartJit(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::kDynamic, app, runtime, owned);
    presenter.SetDynamicPolicy(GuardDynamic());
    EngageDynamic(presenter, *app, "measure lag on time");
    RunTicks(*app, 300ms, {1, 2, 2});
    gpu.measure_lag = std::chrono::microseconds(kPeriod * 6 / 10 / 1000);
    const FrameGenStatus before = presenter.Status();
    // Measured after its refresh is due, before the next. The game (at its
    // own rate, 0.75x) leaves refreshes for generated frames to fill.
    RunWork(*app, 1500ms, {std::chrono::microseconds(kPeriod * 4 / 3 / 1000)});
    const FrameGenStatus after = presenter.Status();
    Check(after.analyses_timed - before.analyses_timed > 20, "measure lag on time: analyses are timed");
    Check(after.analyses_late == before.analyses_late,
          "measure lag on time: none counts late (" + std::to_string(after.analyses_late - before.analyses_late) + " of " +
              std::to_string(after.analyses_timed - before.analyses_timed) + ")");
    Check(Engaged(presenter) && after.dynamic_stand_downs == 0,
          "measure lag on time: no stand-down (" + after.dynamic_reason + ")");
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, "measure lag on time: calls stayed ordered");
}

// Pauses and loading frames (no projection) while engaged: each spoils a
// benefit guard window in a row (nothing new to show), but such windows say
// nothing about what generation adds, and nothing stands down.
void TestPauseAndLoadingDoNotStandDown() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    std::unique_ptr<App> owned;
    App* app = nullptr;
    StartJit(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::kDynamic, app, runtime, owned);
    presenter.SetDynamicPolicy(GuardDynamic());
    EngageDynamic(presenter, *app, "pause and loading");
    RunTicks(*app, 400ms, {1, 2, 2});
    for (int i = 0; i < 2; ++i) {
        SleepPrecise(std::chrono::steady_clock::now() + 1s);
        app->Frame();
    }
    for (int i = 0; i < 4; ++i) {
        app->Frame(false);
        SleepPrecise(std::chrono::steady_clock::now() + 100ms);
    }
    RunTicks(*app, 900ms, {1, 2, 2});
    const FrameGenStatus status = presenter.Status();
    Check(status.pauses >= 2, "pause and loading: the pauses are counted (" + std::to_string(status.pauses) + ")");
    Check(Engaged(presenter) && status.dynamic_stand_downs == 0,
          "pause and loading: nothing stands down (" + status.dynamic_reason + ")");
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, "pause and loading: calls stayed ordered");
}

// A game whose frame times jitter about the refresh period: standing by, the
// runtime's waits quantize it to 0.8x ({1, 1, 1, 2}), so Dynamic engages;
// engaged at its own rate it fills every refresh itself (released at once
// when late, its lead absorbs its long frames), so hardly any frame is
// generated. Showing clearly more distinct frames than the game did alone,
// the engagement pays: too few generated frames (b) or analyses (d) never
// stand it down.
void TestWinningEngagementStays() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    std::unique_ptr<App> owned;
    App* app = nullptr;
    StartJit(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::kDynamic, app, runtime, owned);
    presenter.SetDynamicPolicy(GuardDynamic());
    const auto jitter = JitterWork(runtime.period);
    RunWork(*app, 3000ms, jitter, [&](const XrFrameState&) { return Engaged(presenter); });
    Check(Engaged(presenter), "winning: dynamic engages for a game quantized to 0.8x standing by");
    // Settle, then four or more 300 ms windows judged.
    RunWork(*app, 1600ms, jitter);
    const FrameGenStatus status = presenter.Status();
    const double refresh = 1e9 / static_cast<double>(kPeriod);
    Check(status.distinct_fps > 0.9 * refresh, "winning: engaged, nearly every refresh shows a new frame (" +
                                                   std::to_string(status.distinct_fps) + " fps)");
    Check(Engaged(presenter) && status.dynamic_stand_downs == 0 && status.dynamic_engagements == 1,
          "winning: an engagement showing more than the game alone stays (" + status.dynamic_reason + ")");
    // Its motion measured too late for the few frames it would move: the
    // real frames still fill the refreshes, and it stays.
    gpu.measure_lag = std::chrono::microseconds(4 * kPeriod / 1000);
    const FrameGenStatus before = presenter.Status();
    RunWork(*app, 1200ms, jitter);
    const FrameGenStatus late = presenter.Status();
    Check(late.analyses_late - before.analyses_late > 20 && Engaged(presenter) && late.dynamic_stand_downs == 0,
          "winning: analyses measured late do not stand it down either (" +
              std::to_string(late.analyses_late - before.analyses_late) + " late; " + late.dynamic_reason + ")");
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, "winning: calls stayed ordered");
}

// Turned off while engaged and on again, Dynamic stands by and judges the
// game's rate afresh (its guard and probes start over): a game that holds
// the refresh rate meanwhile is not engaged again.
void TestDynamicToggleStandsBy() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    std::unique_ptr<App> owned;
    App* app = nullptr;
    StartJit(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::kDynamic, app, runtime, owned);
    presenter.SetDynamicPolicy(SteadyDynamic());
    EngageDynamic(presenter, *app, "toggle standby");
    Check(!presenter.Toggle(), "toggle standby: turned off");
    RunTicks(*app, 300ms, {1});
    Check(!presenter.Status().threaded, "toggle standby: turned off, frames pass straight through");
    Check(presenter.Toggle(), "toggle standby: turned on");
    RunTicks(*app, 1000ms, {1});
    const FrameGenStatus status = presenter.Status();
    Check(status.standby && !status.threaded && status.state == FrameGenState::kActive && status.dynamic_engagements == 1,
          "toggle standby: turned on again, a game holding the refresh rate is not engaged (" +
              std::string(status.standby ? "standing by" : "engaged") + ", " +
              std::to_string(status.dynamic_engagements) + " engagements)");
    // Standing by, the reason is not the engagement's from before the toggle.
    Check(status.dynamic_reason.find("ran at") == std::string::npos,
          "toggle standby: standing by again, the old engagement's reason is gone (" + status.dynamic_reason + ")");
    // Slow again: it engages after its own run below the refresh rate.
    EngageDynamic(presenter, *app, "toggle standby");
    Check(presenter.Status().dynamic_engagements == 2, "toggle standby: engages again once the game is slow");
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, "toggle standby: calls stayed ordered");
}

// A hitch is part of a game's pace, not a pause: a 30 fps game whose frames
// take six refreshes now and then still engages Dynamic, and a frame of 150
// ms at a 4x multiplier (an interval of 44 ms) is measured and covered
// across like any other. A pause is at least 250 ms, and at least four of
// the game's own frame intervals.
void TestHitchesAreNotPauses() {
    {
        FrameGenPresenter presenter;
        GpuLog gpu;
        Runtime runtime;
        runtime.paced = true;
        std::unique_ptr<App> owned;
        App* app = nullptr;
        StartJit(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::kDynamic, app, runtime, owned);
        // A six-refresh frame about every quarter second, closer together
        // than the run below the refresh rate engaging takes (QuickDynamic).
        RunTicks(*app, 3000ms, {3, 3, 3, 3, 3, 6}, [&](const XrFrameState&) { return Engaged(presenter); });
        Check(Engaged(presenter), "hitches: a 30 fps game with hitches engages Dynamic");
        presenter.Stop();
        Check(!runtime.ordering_violation && !g_release_violation, "hitches (standing by): calls stayed ordered");
    }
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    std::unique_ptr<App> owned;
    App* app = nullptr;
    StartJit(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::k4, app, runtime, owned);
    app->eye_speed = 0.5;
    for (int i = 0; i < 3; ++i) app->Frame();
    RunWork(*app, 500ms, kLightWork);
    const FrameGenStatus before = presenter.Status();
    RunWork(*app, 1ms, {150ms});
    RunWork(*app, 400ms, kLightWork);
    const FrameGenStatus after = presenter.Status();
    Check(after.pauses == before.pauses, "hitches: a 150 ms frame at 4x is not a pause (" +
                                             std::to_string(after.pauses - before.pauses) + " counted)");
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, "hitches: calls stayed ordered");
}

// Interpolating at the game's own rate, the refresh rate, a real frame
// follows the newest one by a refresh: its own refresh shows its exact copy
// (its capture is needed then), and its motion only a refresh later, for a
// cover frame. An analysis ending after its frame's refresh, within the
// next, is on time.
void TestInterpolateMeasureLagIsOnTime() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    std::unique_ptr<App> owned;
    App* app = nullptr;
    StartJit(presenter, gpu, FrameGenSynthesisMode::kInterpolate, FrameGenMultiplier::kDynamic, app, runtime, owned);
    presenter.SetDynamicPolicy(GuardDynamic());
    RunWork(*app, 3000ms, JitterWork(runtime.period), [&](const XrFrameState&) { return Engaged(presenter); });
    Check(Engaged(presenter), "interpolate on time: dynamic engages");
    // Engaged, the game now ends each frame well within a refresh: one real
    // frame a refresh, each shown its lead of refreshes after its wait (a
    // game that misses none keeps the lead it has).
    XrDuration lead = 0;
    RunWork(*app, 600ms, kLightWork, [&](const XrFrameState& state) {
        // The refresh its wait was released in, and the one it is shown in.
        const auto tick = (std::chrono::steady_clock::now() - runtime.epoch) / std::chrono::nanoseconds(runtime.period);
        const XrTime released = 1'000'000'000 + (tick + 1) * runtime.period;
        lead = std::max<XrDuration>(lead, (state.predictedDisplayTime - released + runtime.period / 2) / runtime.period);
        return false;
    });
    // Measured once that lead has passed after its end: past its own
    // refresh, before the next.
    gpu.measure_lag = std::chrono::microseconds(lead * kPeriod / 1000);
    const FrameGenStatus before = presenter.Status();
    RunWork(*app, 1000ms, kLightWork);
    const FrameGenStatus after = presenter.Status();
    Check(lead >= 1 && after.analyses_timed - before.analyses_timed > 20, "interpolate on time: analyses are timed");
    Check(after.analyses_late == before.analyses_late,
          "interpolate on time: none counts late (" + std::to_string(after.analyses_late - before.analyses_late) +
              " of " + std::to_string(after.analyses_timed - before.analyses_timed) + ", lead " +
              std::to_string(lead) + ")");
    Check(Engaged(presenter) && after.dynamic_stand_downs == 0,
          "interpolate on time: no stand-down (" + after.dynamic_reason + ")");
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, "interpolate on time: calls stayed ordered");
}

// Interpolating at 2x, the refresh before a real frame's own shows it moved:
// its motion is needed then. Measured a refresh and a half after its
// capture, a lead of two refreshes (what a quick game settles at) shows it
// unmoved there (unmeasured); such refreshes count against the lead, which
// grows until its motion is ready in time, and holds there.
void TestInterpolateLeadMakesRoomForAnalysis() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    std::unique_ptr<App> owned;
    App* app = nullptr;
    StartJit(presenter, gpu, FrameGenSynthesisMode::kInterpolate, FrameGenMultiplier::k2, app, runtime, owned);
    for (int i = 0; i < 3; ++i) app->Frame();
    RunWork(*app, 800ms, kLightWork);
    const FrameGenStatus settled = presenter.Status();
    gpu.measure_lag = std::chrono::microseconds(kPeriod * 3 / 2 / 1000);
    RunWork(*app, 800ms, kLightWork);
    const FrameGenStatus before = presenter.Status();
    const int frames = RunWork(*app, 800ms, kLightWork);
    const FrameGenStatus after = presenter.Status();
    Check(settled.lead_slots <= 2, "analysis lead: a quick game's lead settles at two refreshes or fewer (" +
                                       std::to_string(settled.lead_slots) + ")");
    Check(after.lead_slots >= 3, "analysis lead: the lead makes room for the analysis (" +
                                     std::to_string(after.lead_slots) + " refreshes)");
    Check((after.unmeasured_copies - before.unmeasured_copies) * 10 <= static_cast<std::uint64_t>(frames),
          "analysis lead: frames between real frames are moved, not shown unmeasured (" +
              std::to_string(after.unmeasured_copies - before.unmeasured_copies) + " unmeasured of " +
              std::to_string(frames) + " real frames)");
    Check(gpu.unmeasured_moves == 0, "analysis lead: nothing moved before its motion was measured");
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, "analysis lead: calls stayed ordered");
}

// An MSFS-like game on Interpolate and Dynamic (pipelined, ending frames a
// period late, rendering 26 and 18 ms in turn, its analyses 6 ms on the
// optical flow hardware): the benefit guard judges window after window and
// stands nothing down; most analyses end before the frames moved by them
// are needed.
void TestBenefitGuardInterpolateMsfs() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    gpu.ofa = 6ms;
    Runtime runtime;
    runtime.paced = true;
    std::unique_ptr<App> owned;
    App* app = nullptr;
    StartJit(presenter, gpu, FrameGenSynthesisMode::kInterpolate, FrameGenMultiplier::kDynamic, app, runtime, owned);
    presenter.SetDynamicPolicy(GuardDynamic());
    app->end_offset_periods = 1;
    RunPipelined(*app, 900ms, 16ms, 26ms, {}, nullptr, 8ms);
    Check(Engaged(presenter), "interpolate guard: dynamic engages");
    const FrameGenStatus before = presenter.Status();
    RunPipelined(*app, 2500ms, 16ms, 26ms, {}, nullptr, 8ms);
    const FrameGenStatus after = presenter.Status();
    const std::uint64_t timed = after.analyses_timed - before.analyses_timed;
    const std::uint64_t late = after.analyses_late - before.analyses_late;
    Check(timed > 30 && late * 2 < timed, "interpolate guard: analyses are mostly on time (" + std::to_string(late) +
                                              " of " + std::to_string(timed) + " late)");
    Check(Engaged(presenter) && after.dynamic_stand_downs == 0,
          "interpolate guard: nothing stands down (" + after.dynamic_reason + ")");
    Check(after.distinct_fps > 0.85 * after.output_fps, "interpolate guard: refreshes show new frames (" +
                                                            std::to_string(after.distinct_fps) + " of " +
                                                            std::to_string(after.output_fps) + " fps)");
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, "interpolate guard: calls stayed ordered");
}

// --- quad views composed by Frame Generation -----------------------------------------

// Emulated quad views as the layer's compose site hands them over: views 0/1
// peripheral and 2/3 focus, each with a swapchain of its own and of its own
// size, and the layer's compositor outputs the eyes are composed into when
// Frame Generation does not compose them.
const std::array<XrSwapchain, 4> kQuadViews{reinterpret_cast<XrSwapchain>(0x41), reinterpret_cast<XrSwapchain>(0x42),
                                            reinterpret_cast<XrSwapchain>(0x43), reinterpret_cast<XrSwapchain>(0x44)};
const std::array<XrSwapchain, 2> kComposedOutputs{reinterpret_cast<XrSwapchain>(0x45),
                                                  reinterpret_cast<XrSwapchain>(0x46)};
constexpr FrameGenExtent kPeripheryExtent{1000, 1000};
constexpr FrameGenExtent kFocusExtent{800, 700};
constexpr FrameGenExtent kCanvasExtent{1200, 1100};

// Each eye composed from its periphery and its focus view, inset at `left`.
FrameGenComposition QuadComposition(float left, FrameGenExtent canvas = kCanvasExtent) {
    FrameGenComposition composition;
    composition.output = canvas;
    for (std::uint32_t eye = 0; eye < 2; ++eye) {
        FrameGenComposeEye composed;
        composed.peripheral = eye;
        composed.focus = eye + 2;
        composed.focus_rect = {left, 0.3f, left + 0.4f, 0.7f};
        composed.feather = {0.01f, 0.01f};
        composition.eyes.push_back(composed);
    }
    return composition;
}

// A quad views game behind the layer: its four views released (each release
// captured, as the bridge's copy is, unless `uncaptured_release`), then at
// its end the layer offers the frame (ClaimQuadFrame). A claimed frame ends
// with its four views and its composition; any other is composed by the
// layer into its compositor outputs (released as the layer releases them)
// and ends with those two views. The eyes move sideways at `eye_speed` m/s:
// every view of a frame is posed where they are at its display time.
struct QuadApp {
    FrameGenPresenter& presenter;
    Runtime& runtime;
    FrameGenRuntimeCalls calls;
    std::uint32_t images{3}; // each view swapchain's images, cycled
    std::uint32_t image{0};
    std::uint32_t composed_image{0};
    double eye_speed{0.5};
    bool offer{true};       // false: the layer declines (kDeclined)
    std::optional<FrameGenQuadRoute> force; // the layer routes the frame so without offering it
    std::array<bool, 4> uncaptured_release{};
    std::function<float(int)> inset; // each frame's focus rectangle (left edge in output uv)
    FrameGenExtent canvas{kCanvasExtent}; // each eye's composed image
    // Between the claim and the end of a frame (the layer's xrEndFrame, then
    // its forward); false: the layer abandons the frame instead.
    std::function<bool(FrameGenQuadRoute)> after_claim;
    // The game renders nothing (told not to, the headset off): it releases
    // no view and ends its frames without layers.
    bool no_layers{false};
    const void* end_next{nullptr};
    const void* projection_next{nullptr};
    struct Ended {
        XrTime time{0};
        FrameGenQuadRoute route{FrameGenQuadRoute::kDeclined};
        float x{0.0f};
    };
    std::vector<Ended> ended;
    std::vector<double> release_end_ms; // per frame: its views' releases and its end, milliseconds
    int frames{0};

    QuadApp(FrameGenPresenter& p, Runtime& r) : presenter(p), runtime(r), calls(r.Calls()) {}

    float X(XrTime time) const {
        return static_cast<float>(eye_speed * static_cast<double>(time - 1'000'000'000) * 1e-9);
    }

    XrFrameState Wait() {
        XrFrameWaitInfo info{XR_TYPE_FRAME_WAIT_INFO};
        XrFrameState state{XR_TYPE_FRAME_STATE};
        Check(XR_SUCCEEDED(presenter.WaitFrame(kSession, &info, &state, calls)), "quad app wait");
        return state;
    }

    void Begin() {
        XrFrameBeginInfo info{XR_TYPE_FRAME_BEGIN_INFO};
        Check(XR_SUCCEEDED(presenter.BeginFrame(kSession, &info, calls)), "quad app begin");
    }

    void Release() {
        image = (image + 1) % images;
        for (std::size_t i = 0; i < kQuadViews.size(); ++i) {
            presenter.NoteRelease(kQuadViews[i], image);
            if (!uncaptured_release[i]) presenter.CaptureOnRelease(kQuadViews[i], image);
        }
        uncaptured_release = {};
    }

    XrResult End(XrTime time) {
        if (no_layers) {
            XrFrameEndInfo info{XR_TYPE_FRAME_END_INFO};
            info.displayTime = time;
            info.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
            return presenter.EndFrame(kSession, &info, calls);
        }
        const float x = X(time);
        std::array<XrCompositionLayerProjectionView, 4> source{};
        for (std::size_t i = 0; i < source.size(); ++i) {
            source[i] = {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW};
            source[i].pose.orientation.w = 1.0f;
            source[i].pose.position.x = x;
            source[i].fov = i < 2 ? XrFovf{-0.8f, 0.8f, 0.8f, -0.8f} : XrFovf{-0.3f, 0.3f, 0.3f, -0.3f};
            const FrameGenExtent extent = i < 2 ? kPeripheryExtent : kFocusExtent;
            source[i].subImage.swapchain = kQuadViews[i];
            source[i].subImage.imageRect = {{0, 0}, {static_cast<std::int32_t>(extent.width),
                                                     static_cast<std::int32_t>(extent.height)}};
        }
        XrCompositionLayerProjection projection{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
        projection.next = projection_next;
        projection.space = kSpace;
        projection.viewCount = 4;
        projection.views = source.data();
        FrameGenQuadFrame quad;
        if (force) {
            quad.route = *force;
        } else if (offer) {
            quad.route = presenter.ClaimQuadFrame(projection);
        }
        ended.push_back({time, quad.route, x});
        const int frame = frames++;
        if (after_claim && !after_claim(quad.route)) {
            presenter.AbandonFrame(time);
            return XR_SUCCESS;
        }
        XrFrameEndInfo info{XR_TYPE_FRAME_END_INFO};
        info.next = end_next;
        info.displayTime = time;
        info.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
        std::array<XrCompositionLayerProjectionView, 2> composed{};
        XrCompositionLayerProjection composed_layer{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
        const XrCompositionLayerBaseHeader* layer = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&projection);
        if (quad.route == FrameGenQuadRoute::kClaimed) {
            quad.composition = QuadComposition(inset ? inset(frame) : 0.3f, canvas);
            for (std::size_t eye = 0; eye < 2; ++eye) {
                quad.eyes[eye] = source[eye];
                quad.eyes[eye].subImage = {};
            }
        } else {
            composed_image = (composed_image + 1) % 3;
            for (std::size_t eye = 0; eye < 2; ++eye) {
                presenter.CaptureOnRelease(kComposedOutputs[eye], composed_image);
                presenter.NoteRelease(kComposedOutputs[eye], composed_image);
                {
                    // What the runtime shows from the layer's compositor
                    // outputs from now on: this frame's image (its eye at x).
                    std::scoped_lock lock(g_xr_mutex);
                    g_shown[kComposedOutputs[eye]] = x;
                }
                composed[eye] = source[eye];
                composed[eye].subImage.swapchain = kComposedOutputs[eye];
                composed[eye].subImage.imageRect = {{0, 0}, {static_cast<std::int32_t>(canvas.width),
                                                             static_cast<std::int32_t>(canvas.height)}};
            }
            composed_layer.space = kSpace;
            composed_layer.next = projection_next;
            composed_layer.viewCount = 2;
            composed_layer.views = composed.data();
            layer = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&composed_layer);
            if (quad.route == FrameGenQuadRoute::kUncaptured) {
                quad.composition = QuadComposition(inset ? inset(frame) : 0.3f, canvas);
                quad.source_views = source;
                quad.source_space = kSpace;
            }
        }
        info.layerCount = 1;
        info.layers = &layer;
        return presenter.EndFrame(kSession, &info, calls, &quad);
    }

    XrFrameState Frame(std::chrono::microseconds work = 0us) {
        const XrFrameState state = Wait();
        Begin();
        if (work.count()) SleepPrecise(std::chrono::steady_clock::now() + work);
        const auto released = std::chrono::steady_clock::now();
        if (!no_layers) Release();
        Check(XR_SUCCEEDED(End(state.predictedDisplayTime)), "quad app end");
        release_end_ms.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - released).count());
        return state;
    }

    int Run(std::chrono::milliseconds duration, std::chrono::microseconds work = 4000us,
            const std::function<bool()>& until = {}) {
        return RunWorks(duration, {work}, until);
    }

    // Frames working works[i % size] each.
    int RunWorks(std::chrono::milliseconds duration, const std::vector<std::chrono::microseconds>& works,
                 const std::function<bool()>& until = {}) {
        const auto start = std::chrono::steady_clock::now();
        int count = 0;
        while (std::chrono::steady_clock::now() - start < duration) {
            Frame(works[static_cast<std::size_t>(count) % works.size()]);
            ++count;
            if (until && until()) break;
        }
        return count;
    }

    std::size_t Routed(FrameGenQuadRoute route, std::size_t from = 0) const {
        return static_cast<std::size_t>(std::count_if(ended.begin() + static_cast<std::ptrdiff_t>(std::min(from, ended.size())),
                                                      ended.end(), [&](const Ended& e) { return e.route == route; }));
    }
};

void StartQuad(FrameGenPresenter& presenter, GpuLog& gpu, FrameGenSynthesisMode mode, FrameGenMultiplier multiplier) {
    gpu.threaded = true;
    gpu.jit = true;
    gpu.composition = true;
    StartPresenter(presenter, gpu, mode, kFormat, kAppUsage, multiplier);
    for (const XrSwapchain view : kQuadViews) presenter.TrackSwapchain(view, kFormat, 1, kAppUsage);
    for (const XrSwapchain output : kComposedOutputs) presenter.TrackSwapchain(output, kFormat, 1, kAppUsage);
    std::scoped_lock lock(g_xr_mutex);
    for (const XrSwapchain output : kComposedOutputs) g_shown.erase(output);
}

// A quad views game's work per frame against a paced runtime, standing by:
// each frame takes ticks[i] refreshes, its work ending 3 ms before the last
// (QuadApp::RunWorks; as RunTicks).
std::vector<std::chrono::microseconds> QuadTicks(const Runtime& runtime, const std::vector<int>& ticks) {
    std::vector<std::chrono::microseconds> works;
    for (const int tick : ticks) {
        works.push_back(std::chrono::duration_cast<std::chrono::microseconds>(
                            std::chrono::nanoseconds(tick * runtime.period)) -
                        3ms);
    }
    return works;
}

// The submissions' first view positions (the eyes move +x) never step back:
// nothing older is shown after anything newer. Returns the steps back.
std::size_t StepsBack(Runtime& runtime, std::size_t first) {
    std::scoped_lock lock(g_xr_mutex);
    std::size_t backwards = 0;
    std::optional<float> last;
    for (std::size_t i = first; i < runtime.submitted_left_x.size(); ++i) {
        if (runtime.submitted_swapchains[i].empty()) continue;
        backwards += last && runtime.submitted_left_x[i] + 1e-6f < *last ? 1 : 0;
        last = runtime.submitted_left_x[i];
    }
    return backwards;
}

bool ShowsComposedOutputs(const Submission& submission) {
    return submission.swapchains.size() == 2 && submission.swapchains[0] == kComposedOutputs[0] &&
           submission.swapchains[1] == kComposedOutputs[1];
}

// Frame Generation's own output images, not the game's or the layer's.
bool ShowsFrameGenOutputs(const Submission& submission) {
    if (submission.swapchains.size() != 2) return false;
    for (const XrSwapchain swapchain : submission.swapchains) {
        if (std::find(kQuadViews.begin(), kQuadViews.end(), swapchain) != kQuadViews.end() ||
            std::find(kComposedOutputs.begin(), kComposedOutputs.end(), swapchain) != kComposedOutputs.end() ||
            swapchain == kLeft || swapchain == kRight) {
            return false;
        }
    }
    return true;
}

int Composed(GpuLog& gpu, const std::function<bool(const GpuLog::Composed&)>& match) {
    std::scoped_lock lock(gpu.syntheses_mutex);
    return static_cast<int>(std::count_if(gpu.composed.begin(), gpu.composed.end(), match));
}

// Engaged, every frame is claimed: its four views are captured at release,
// measured with their composition, and every refresh, real or generated, is
// composed into one output image per eye of the canvas's size; the runtime
// gets two views, posed as the periphery, showing what was written for them.
void TestQuadClaimAndCompose() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    StartQuad(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::k2);
    QuadApp app(presenter, runtime);
    for (int i = 0; i < 3; ++i) app.Frame();
    Check(gpu.captures == 0, "quad: nothing captured before engagement");
    const std::size_t first = runtime.Submissions();
    const std::size_t first_frame = app.ended.size();
    const auto start = std::chrono::steady_clock::now();
    const int frames = app.Run(1200ms);
    const double elapsed = Seconds(std::chrono::steady_clock::now() - start);
    const FrameGenStatus status = presenter.Status();
    Check(status.threaded && status.quad, "quad: Frame Generation composes the quad views itself");
    const std::size_t claimed = app.Routed(FrameGenQuadRoute::kClaimed, first_frame);
    Check(claimed + 2 >= static_cast<std::size_t>(frames) && status.quad_claimed == claimed,
          "quad: every engaged frame is claimed (" + std::to_string(claimed) + " of " + std::to_string(frames) + ")");
    Check(gpu.captures >= static_cast<int>(4 * claimed),
          "quad: each claimed frame's four views are captured (" + std::to_string(gpu.captures.load()) + ")");
    Check(gpu.last.size() == 4 && gpu.last[0].request.extent.width == kPeripheryExtent.width &&
              gpu.last[2].request.extent.width == kFocusExtent.width && gpu.last[2].source.swapchain == kQuadViews[2],
          "quad: the four views are measured, each at its own size");
    Check(gpu.composed_analyses == gpu.analyzes && gpu.analyzes >= static_cast<int>(claimed) - 1,
          "quad: every analysis has the frame's composition (" + std::to_string(gpu.composed_analyses.load()) + " of " +
              std::to_string(gpu.analyzes.load()) + ")");
    const auto log = runtime.Snapshot();
    std::size_t own = 0;
    for (std::size_t i = first + 4; i < log.size(); ++i) own += ShowsFrameGenOutputs(log[i]) ? 1 : 0;
    Check(own + 4 + first >= log.size(), "quad: refreshes show Frame Generation's composed outputs (" +
                                             std::to_string(own) + " of " + std::to_string(log.size() - first) + ")");
    Check(runtime.not_stereo == 0, "quad: the runtime never gets four views");
    Check(runtime.mismatched_images == 0, "quad: every image shown was composed for its views (" +
                                              std::to_string(runtime.mismatched_images.load()) + " mismatched)");
    {
        std::scoped_lock lock(g_xr_mutex);
        Check(g_creates == 2 && g_create_sizes[0].first == kCanvasExtent.width &&
                  g_create_sizes[0].second == kCanvasExtent.height && g_create_sizes[1] == g_create_sizes[0],
              "quad: one output image per eye, of the canvas's size (" + std::to_string(g_creates) + " made)");
    }
    const int moved = Composed(gpu, [](const GpuLog::Composed& entry) {
        return entry.mode == FrameGenSynthesisMode::kExtrapolate && entry.fraction > 0.0f;
    });
    bool composed_only = false;
    {
        std::scoped_lock lock(gpu.syntheses_mutex);
        composed_only = gpu.syntheses.size() == gpu.composed.size();
    }
    Check(moved > frames / 2 && composed_only,
          "quad: frames between real frames are composed from them (" + std::to_string(moved) + ")");
    const double refresh = 1e9 / static_cast<double>(kPeriod);
    Check(static_cast<double>(runtime.Submissions() - first) / elapsed > refresh * 0.85, "quad: every refresh gets a frame");
    Check(status.distinct_fps > 0.8 * status.output_fps, "quad: refreshes show new frames (" +
                                                             std::to_string(status.distinct_fps) + " of " +
                                                             std::to_string(status.output_fps) + " fps)");
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, "quad: calls stayed ordered");
}

// The views are set up from the first engaged frame (the backend sets a view
// up when its release was not captured): its claim reports it uncaptured,
// the layer composes it, it is shown as it is at its own refresh, and the
// frames after it are claimed.
void TestQuadSetupThroughComposedFrame() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    gpu.setup_views = true;
    Runtime runtime;
    runtime.paced = true;
    StartQuad(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::k2);
    QuadApp app(presenter, runtime);
    for (int i = 0; i < 3; ++i) app.Frame();
    const std::size_t first_frame = app.ended.size();
    app.Run(600ms);
    std::size_t setup = app.ended.size();
    for (std::size_t i = first_frame; i < app.ended.size(); ++i) {
        if (app.ended[i].route != FrameGenQuadRoute::kNotPresenting) {
            setup = i;
            break;
        }
    }
    Check(setup < app.ended.size() && app.ended[setup].route == FrameGenQuadRoute::kUncaptured,
          "quad set-up: the first engaged frame's views were not captured");
    Check(app.Routed(FrameGenQuadRoute::kUncaptured) == 1 && app.ended.size() > setup + 5 &&
              app.Routed(FrameGenQuadRoute::kClaimed, setup + 1) == app.ended.size() - setup - 1,
          "quad set-up: every frame after it is claimed");
    const FrameGenStatus status = presenter.Status();
    Check(status.quad_setups == 1 && gpu.setups == 1, "quad set-up: the views are set up once");
    const auto log = runtime.Snapshot();
    const float x = app.ended[setup].x;
    const auto shown = std::find_if(log.begin(), log.end(), [&](const Submission& submission) {
        return ShowsComposedOutputs(submission) && submission.time >= app.ended[setup].time - kPeriod / 2;
    });
    Check(shown != log.end(), "quad set-up: the frame is shown as the layer composed it");
    {
        std::scoped_lock lock(g_xr_mutex);
        const std::size_t index = static_cast<std::size_t>(shown - log.begin());
        Check(std::abs(runtime.submitted_left_x[index] - x) < 1e-6f,
              "quad set-up: at its own refresh, its own composed views");
    }
    Check(runtime.not_stereo == 0 && runtime.mismatched_images == 0, "quad set-up: two views, images matching them");
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, "quad set-up: calls stayed ordered");
}

// Frames the layer composes while Frame Generation composes the rest are
// queued in order at their own display time: each is shown from its own
// refresh, the frames before it are shown before it, and nothing older (the
// frame passed through before the start) is shown after anything newer.
void TestQuadFallbackShownAsIs() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    StartQuad(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::k2);
    QuadApp app(presenter, runtime);
    for (int i = 0; i < 3; ++i) app.Frame();
    app.Run(300ms);
    const std::size_t first = runtime.Submissions();
    const std::size_t first_frame = app.ended.size();
    const auto start = std::chrono::steady_clock::now();
    for (int i = 0; std::chrono::steady_clock::now() - start < 1200ms; ++i) {
        // Every fifth frame is not a frame of Frame Generation's own (the
        // layer composes it, as when the claim finds it busy).
        app.force = i % 5 == 4 ? std::optional<FrameGenQuadRoute>(FrameGenQuadRoute::kBusy) : std::nullopt;
        app.Frame(4000us);
    }
    app.force.reset();
    app.Run(100ms); // the last frames the layer composed reach their refreshes
    const auto log = runtime.Snapshot();
    std::vector<float> left_x;
    {
        std::scoped_lock lock(g_xr_mutex);
        left_x.assign(runtime.submitted_left_x.begin() + static_cast<std::ptrdiff_t>(first), runtime.submitted_left_x.end());
    }
    std::size_t busy = 0, shown_in_time = 0;
    std::string off;
    for (std::size_t i = first_frame; i < app.ended.size(); ++i) {
        if (app.ended[i].route != FrameGenQuadRoute::kBusy) continue;
        ++busy;
        // First shown at its own refresh (half a refresh either side), never before.
        bool shown = false;
        for (std::size_t s = first; s < log.size() && !shown; ++s) {
            if (ShowsComposedOutputs(log[s]) && std::abs(left_x[s - first] - app.ended[i].x) < 1e-6f) {
                shown = true;
                const XrDuration early = app.ended[i].time - log[s].time;
                if (std::llabs(early) <= kPeriod / 2) {
                    ++shown_in_time;
                } else {
                    off += " " + std::to_string(static_cast<double>(early) / static_cast<double>(kPeriod)) + " early";
                }
            }
        }
        if (!shown) off += " never";
    }
    Check(busy >= 10 && shown_in_time == busy, "fallback as is: each frame the layer composed is first shown at its own "
                                               "refresh (" + std::to_string(shown_in_time) + " of " +
                                                   std::to_string(busy) + ";" + off + ")");
    std::size_t backwards = 0;
    for (std::size_t i = 1; i < left_x.size(); ++i) backwards += left_x[i] + 1e-6f < left_x[i - 1] ? 1 : 0;
    Check(backwards == 0, "fallback as is: nothing older is shown after anything newer (" + std::to_string(backwards) +
                              " steps back)");
    const FrameGenStatus status = presenter.Status();
    Check(status.quad && status.threaded, "fallback as is: Frame Generation still composes the rest");
    Check(Composed(gpu, [](const GpuLog::Composed& entry) { return entry.fraction > 0.0f; }) > 20,
          "fallback as is: frames are still generated between the claimed ones");
    Check(runtime.not_stereo == 0 && runtime.mismatched_images == 0, "fallback as is: two views, images matching them");
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, "fallback as is: calls stayed ordered");
}

// A claimed frame never reaches the runtime with its four views: not when
// the session stops between its claim and its end, not when presenting from
// the presenter thread ends meanwhile (it is shown composed if the thread is
// still presenting when it ends, else not at all), and an abandoned claim
// does not keep later frames from being claimed.
void TestQuadNeverSubmitsFourViews() {
    {
        FrameGenPresenter presenter;
        GpuLog gpu;
        Runtime runtime;
        runtime.paced = true;
        StartQuad(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::k2);
        QuadApp app(presenter, runtime);
        for (int i = 0; i < 3; ++i) app.Frame();
        app.Run(300ms);
        bool stopped = false;
        std::size_t before = 0;
        app.after_claim = [&](FrameGenQuadRoute route) {
            if (route == FrameGenQuadRoute::kClaimed && !stopped) {
                stopped = true;
                presenter.Stop();
                before = runtime.Submissions();
            }
            return true;
        };
        const XrFrameState state = app.Wait();
        app.Begin();
        app.Release();
        Check(app.End(state.predictedDisplayTime) == XR_SUCCESS && stopped,
              "four views (stop): a claimed frame ending after the session stopped is swallowed");
        Check(runtime.Submissions() == before && runtime.not_stereo == 0,
              "four views (stop): nothing reaches the runtime");
        Check(!runtime.ordering_violation && !g_release_violation, "four views (stop): calls stayed ordered");
    }
    {
        FrameGenPresenter presenter;
        GpuLog gpu;
        Runtime runtime;
        runtime.paced = true;
        StartQuad(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::k2);
        QuadApp app(presenter, runtime);
        for (int i = 0; i < 3; ++i) app.Frame();
        app.Run(300ms);
        // Turned off between the claim and the end: the next wait (another
        // thread's) drains the presenter thread, which presents the frame at
        // its own refresh before it stops.
        std::optional<XrFrameState> next;
        std::thread waiter;
        float claimed_x = 0.0f;
        app.after_claim = [&](FrameGenQuadRoute route) {
            if (route == FrameGenQuadRoute::kClaimed && !waiter.joinable()) {
                claimed_x = app.ended.back().x;
                Check(!presenter.Toggle(), "four views (exit): turned off");
                waiter = std::thread([&] { next = app.Wait(); });
                // The frame then ends before its own refresh, already draining.
                SleepPrecise(std::chrono::steady_clock::now() + 4ms);
            }
            return true;
        };
        const XrFrameState state = app.Wait();
        app.Begin();
        app.Release();
        Check(app.End(state.predictedDisplayTime) == XR_SUCCESS, "four views (exit): the claimed frame ends");
        waiter.join();
        app.after_claim = nullptr;
        Check(next.has_value() && !presenter.Status().threaded, "four views (exit): the next wait went inline");
        app.Begin();
        app.Release();
        Check(app.End(next->predictedDisplayTime) == XR_SUCCESS, "four views (exit): the inline frame ends");
        app.Run(200ms);
        const auto log = runtime.Snapshot();
        bool shown = false;
        {
            std::scoped_lock lock(g_xr_mutex);
            for (std::size_t i = 0; i < log.size(); ++i) {
                shown = shown || (ShowsFrameGenOutputs(log[i]) && std::abs(runtime.submitted_left_x[i] - claimed_x) < 1e-6f);
            }
        }
        // Draining, the presenter thread shows every kept frame up to its
        // own refresh before it stops: the claimed frame is not dropped.
        Check(shown, "four views (exit): the claimed frame is shown, composed, before the presenter thread stops");
        Check(app.Routed(FrameGenQuadRoute::kNotPresenting) >= 10 && ShowsComposedOutputs(log.back()),
              "four views (exit): the layer composes the frames after it");
        Check(runtime.not_stereo == 0, "four views (exit): the runtime never gets four views");
        presenter.Stop();
        Check(!runtime.ordering_violation && !g_release_violation, "four views (exit): calls stayed ordered");
    }
    {
        FrameGenPresenter presenter;
        GpuLog gpu;
        Runtime runtime;
        runtime.paced = true;
        StartQuad(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::k2);
        QuadApp app(presenter, runtime);
        for (int i = 0; i < 3; ++i) app.Frame();
        app.Run(300ms);
        bool abandoned = false;
        app.after_claim = [&](FrameGenQuadRoute route) {
            if (route == FrameGenQuadRoute::kClaimed && !abandoned) {
                abandoned = true;
                return false;
            }
            return true;
        };
        const std::size_t from = app.ended.size();
        const auto start = std::chrono::steady_clock::now();
        const int frames = app.Run(500ms);
        Check(abandoned, "four views (abandon): a claimed frame was abandoned");
        Check(app.Routed(FrameGenQuadRoute::kClaimed, from) + 3 >= static_cast<std::size_t>(frames) &&
                  frames / Seconds(std::chrono::steady_clock::now() - start) > 35.0,
              "four views (abandon): the frames after it are claimed, at the game's pace");
        Check(runtime.not_stereo == 0, "four views (abandon): the runtime never gets four views");
        presenter.Stop();
        Check(!runtime.ordering_violation && !g_release_violation, "four views (abandon): calls stayed ordered");
    }
    {
        // Claimed frames none of which can be written: until the layer
        // composes again, every refresh shows the frame passed through
        // before the start, never a claimed frame's own layers.
        FrameGenPresenter presenter;
        GpuLog gpu;
        gpu.compose_fail = true;
        Runtime runtime;
        runtime.paced = true;
        StartQuad(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::k2);
        QuadApp app(presenter, runtime);
        for (int i = 0; i < 3; ++i) app.Frame();
        const std::size_t first = runtime.Submissions();
        app.Run(400ms);
        Check(app.Routed(FrameGenQuadRoute::kClaimed) >= 3, "four views (never written): frames are claimed");
        const auto log = runtime.Snapshot();
        std::size_t shown = 0;
        for (std::size_t i = first; i < log.size(); ++i) shown += log[i].layers == 1 && log[i].swapchains.size() == 2 ? 1 : 0;
        Check(shown == log.size() - first && runtime.not_stereo == 0,
              "four views (never written): every refresh shows two views (" + std::to_string(shown) + " of " +
                  std::to_string(log.size() - first) + ")");
        presenter.Stop();
        Check(!runtime.ordering_violation && !g_release_violation, "four views (never written): calls stayed ordered");
    }
}

// A claimed frame's end is its own, ahead of a frame dropped after its
// claim (the presenter thread stopped, its unclaimed frame dropped by the
// next wait): the dropped frame's end is swallowed, and presenting resumes
// without frames left in flight.
void TestQuadClaimAheadOfDroppedFrames() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    StartQuad(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::k2);
    presenter.SetRetryPolicy(50ms, 3);
    QuadApp app(presenter, runtime);
    for (int i = 0; i < 3; ++i) app.Frame();
    app.Run(300ms);
    // Frame N begun, frame N + 1 waited (pipelined), then N claimed.
    const XrFrameState n = app.Wait();
    app.Begin();
    app.Release();
    const XrFrameState n1 = app.Wait();
    std::optional<XrFrameState> n2;
    app.after_claim = [&](FrameGenQuadRoute route) {
        Check(route == FrameGenQuadRoute::kClaimed, "dropped: frame N is claimed");
        // The presenter thread stops (a runtime failure); the wait for N + 2
        // drops N + 1, which is not claimed.
        runtime.fail_next_wait = true;
        const auto deadline = std::chrono::steady_clock::now() + 1s;
        while (presenter.Status().threaded && std::chrono::steady_clock::now() < deadline) {
            SleepPrecise(std::chrono::steady_clock::now() + 2ms);
        }
        Check(!presenter.Status().threaded, "dropped: the presenter thread stopped");
        n2 = app.Wait();
        return true;
    };
    Check(app.End(n.predictedDisplayTime) == XR_SUCCESS, "dropped: frame N ends");
    app.after_claim = nullptr;
    const std::size_t before = runtime.Submissions();
    app.Begin();
    app.Release();
    Check(app.End(n1.predictedDisplayTime) == XR_SUCCESS, "dropped: frame N + 1 ends");
    Check(runtime.Submissions() == before, "dropped: the dropped frame reaches nothing");
    app.Begin();
    app.Release();
    Check(app.End(n2->predictedDisplayTime) == XR_SUCCESS, "dropped: frame N + 2 ends");
    Check(runtime.Submissions() == before + 1 && ShowsComposedOutputs(runtime.Snapshot().back()),
          "dropped: frame N + 2 is shown as the layer composed it");
    // Retried after the pause: composing resumes with nothing in flight.
    const std::size_t from = app.ended.size();
    std::chrono::steady_clock::duration longest{};
    auto last = std::chrono::steady_clock::now();
    const auto start = last;
    while (std::chrono::steady_clock::now() - start < 1500ms) {
        app.Frame(4000us);
        const auto now = std::chrono::steady_clock::now();
        longest = std::max(longest, now - last);
        last = now;
    }
    Check(presenter.Status().quad && app.Routed(FrameGenQuadRoute::kClaimed, from) > 20,
          "dropped: composing resumes after the pause");
    Check(longest < 300ms, "dropped: no frame is held for one left in flight (" +
                               std::to_string(Seconds(longest)) + " s)");
    Check(runtime.not_stereo == 0, "dropped: the runtime never gets four views");
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, "dropped: calls stayed ordered");
}

// Every frame written from a claimed frame, its own refresh's or a generated
// one, is composed with that frame's composition (its inset) and shows its
// eye views, even while newer frames with another inset are kept.
void TestQuadKeepsRealFramesInset() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    StartQuad(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::k2);
    QuadApp app(presenter, runtime);
    app.inset = [](int frame) { return 0.2f + 0.005f * static_cast<float>(frame % 40); };
    for (int i = 0; i < 3; ++i) app.Frame();
    app.Run(1000ms);
    std::size_t matched = 0, total = 0;
    {
        std::scoped_lock lock(gpu.syntheses_mutex);
        for (const GpuLog::Composed& entry : gpu.composed) {
            const auto analysis = gpu.analysis_compositions.find(entry.frame);
            ++total;
            matched += analysis != gpu.analysis_compositions.end() &&
                               analysis->second.eyes[0].focus_rect == entry.composition.eyes[0].focus_rect &&
                               analysis->second.eyes[1].focus_rect == entry.composition.eyes[1].focus_rect
                           ? 1
                           : 0;
        }
    }
    Check(total > 60 && matched == total, "inset: every frame is composed with its real frame's inset (" +
                                              std::to_string(matched) + " of " + std::to_string(total) + ")");
    Check(runtime.mismatched_images == 0, "inset: every frame shows its real frame's eye views (" +
                                              std::to_string(runtime.mismatched_images.load()) + " mismatched)");
    Check(runtime.not_stereo == 0, "inset: the runtime never gets four views");
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, "inset: calls stayed ordered");
}

// The layer declines its frames: the presenter
// thread restarts on the layer's composed views (canvas), then, offered
// again, composing quad views itself; the output images serve both.
void TestQuadDeclinedSwitchesToCanvas() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    StartQuad(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::k2);
    QuadApp app(presenter, runtime);
    for (int i = 0; i < 3; ++i) app.Frame();
    app.Run(400ms);
    Check(presenter.Status().quad, "declined: composing quad views first");
    app.offer = false;
    app.Run(2000ms, 4000us, [&] {
        const FrameGenStatus status = presenter.Status();
        return status.threaded && !status.quad;
    });
    Check(presenter.Status().threaded && !presenter.Status().quad, "declined: restarts on the composed views");
    const std::size_t first = runtime.Submissions();
    app.Run(500ms);
    Check(gpu.last.size() == 2 && gpu.last[0].source.swapchain == kComposedOutputs[0] &&
              presenter.CapturesFrom(kComposedOutputs[0]) && !presenter.CapturesFrom(kQuadViews[0]),
          "declined: frames are generated from the composed views");
    const auto log = runtime.Snapshot();
    std::size_t own = 0;
    for (std::size_t i = first; i < log.size(); ++i) own += ShowsFrameGenOutputs(log[i]) ? 1 : 0;
    Check(own * 10 >= (log.size() - first) * 9, "declined: refreshes show Frame Generation's frames");
    app.offer = true;
    app.Run(2000ms, 4000us, [&] { return presenter.Status().quad; });
    const std::size_t from = app.ended.size();
    app.Run(300ms);
    Check(presenter.Status().quad && app.Routed(FrameGenQuadRoute::kClaimed, from) > 10,
          "declined: offered again, it composes quad views again");
    {
        std::scoped_lock lock(g_xr_mutex);
        Check(g_creates == 2, "declined: switching reallocates no output (" + std::to_string(g_creates) + " made)");
    }
    Check(runtime.not_stereo == 0 && runtime.mismatched_images == 0, "declined: two views, images matching them");
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, "declined: calls stayed ordered");
}

// Composed frames that keep failing to be written hand the quad views back
// to the layer for a while (doubling), without pausing Frame Generation or
// using its retries: it stands by meanwhile (the presenter thread stops, and
// the layer's frames go straight to the runtime, each with its own views),
// and composing resumes afterwards.
void TestQuadWriteFailuresDecline() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    StartQuad(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::k2);
    presenter.SetQuadDecline(500ms, 2000ms);
    QuadApp app(presenter, runtime);
    for (int i = 0; i < 3; ++i) app.Frame();
    app.Run(400ms);
    const FrameGenStatus before = presenter.Status();
    Check(before.quad && before.quad_write_declines == 0, "write failures: composing first");
    gpu.compose_fail = true;
    app.Run(1000ms, 4000us, [&] { return presenter.Status().quad_write_declines > 0; });
    const auto declined_at = std::chrono::steady_clock::now();
    FrameGenStatus status = presenter.Status();
    Check(status.quad_write_declines == 1 && status.quad_declining && gpu.compose_failures >= 10 &&
              gpu.compose_failures <= 20,
          "write failures: ten failed writes in a row hand the views back (" +
              std::to_string(gpu.compose_failures.load()) + " failed)");
    Check(status.state == FrameGenState::kActive && status.failures == before.failures && !status.retry_pending,
          "write failures: Frame Generation is not paused, nor counts failures toward a pause");
    app.Run(100ms); // the frames in flight drain
    const std::size_t first = runtime.Submissions();
    const std::size_t from = app.ended.size();
    app.Run(300ms);
    status = presenter.Status();
    Check(app.Routed(FrameGenQuadRoute::kNotPresenting, from) == app.ended.size() - from,
          "write failures: while declined, the layer composes every frame");
    Check(!status.threaded && status.state == FrameGenState::kActive && status.full_rate && status.quad_declining &&
              presenter.OsdText().find("Standby") != std::string::npos,
          "write failures: while declined, Frame Generation stands by (" + presenter.OsdText() + ")");
    const auto log = runtime.Snapshot();
    std::size_t as_is = 0;
    for (std::size_t i = first; i < log.size(); ++i) as_is += ShowsComposedOutputs(log[i]) ? 1 : 0;
    Check(as_is == log.size() - first && log.size() - first + 3 >= app.ended.size() - from,
          "write failures: each frame the layer composes goes straight to the runtime (" + std::to_string(as_is) +
              " of " + std::to_string(log.size() - first) + " refreshes, " + std::to_string(app.ended.size() - from) +
              " frames)");
    Check(runtime.mismatched_images == 0, "write failures: every image shown matches its views");
    gpu.compose_fail = false;
    app.Run(1000ms, 4000us, [&] { return !presenter.Status().quad_declining; });
    const double first_decline = Seconds(std::chrono::steady_clock::now() - declined_at);
    const std::size_t resumed = app.ended.size();
    app.Run(300ms);
    status = presenter.Status();
    Check(first_decline >= 0.45 && app.Routed(FrameGenQuadRoute::kClaimed, resumed) > 10 && status.quad_write_declines == 1,
          "write failures: composing resumes after the decline (" + std::to_string(first_decline) + " s)");
    // Failing again: the next decline lasts twice as long.
    gpu.compose_fail = true;
    app.Run(1000ms, 4000us, [&] { return presenter.Status().quad_write_declines > 1; });
    const auto again = std::chrono::steady_clock::now();
    gpu.compose_fail = false;
    app.Run(2000ms, 4000us, [&] { return !presenter.Status().quad_declining; });
    const double second_decline = Seconds(std::chrono::steady_clock::now() - again);
    Check(presenter.Status().quad_write_declines == 2 && second_decline >= 0.9,
          "write failures: the next decline doubles (" + std::to_string(second_decline) + " s)");
    Check(runtime.not_stereo == 0, "write failures: the runtime never gets four views");
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, "write failures: calls stayed ordered");
}

// Dynamic standing by on quad views: the four views stay the capture
// targets (the layer's composed views never take them over), nothing is
// captured, and the layer composes every frame.
void TestQuadStandbyRecordsViewTargets() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    StartQuad(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::kDynamic);
    QuadApp app(presenter, runtime);
    const int frames = app.Run(800ms);
    const FrameGenStatus status = presenter.Status();
    Check(status.standby && !status.threaded && !status.quad, "standby: Dynamic stands by");
    Check(std::all_of(kQuadViews.begin(), kQuadViews.end(), [&](XrSwapchain view) { return presenter.CapturesFrom(view); }) &&
              !presenter.CapturesFrom(kComposedOutputs[0]) && !presenter.CapturesFrom(kComposedOutputs[1]),
          "standby: the four views stay the capture targets");
    Check(gpu.captures == 0 && gpu.executes == 0, "standby: nothing is captured or analyzed");
    Check(app.Routed(FrameGenQuadRoute::kNotPresenting) == static_cast<std::size_t>(frames) &&
              status.quad_declined == static_cast<std::uint64_t>(frames),
          "standby: the layer composes every frame");
    Check(runtime.not_stereo == 0, "standby: the runtime never gets four views");
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, "standby: calls stayed ordered");
}

// The claim tests what the backend's analysis does: each view's latest
// release captured. A view whose latest release was not captured (the same
// image as its last capture: only the release count tells) is not claimed;
// the layer composes that frame, and the next is claimed again.
void TestQuadClaimNeedsLatestCapture() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    StartQuad(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::k2);
    QuadApp app(presenter, runtime);
    app.images = 1; // every release is image 0
    for (int i = 0; i < 3; ++i) app.Frame();
    app.Run(300ms);
    Check(app.ended.back().route == FrameGenQuadRoute::kClaimed, "latest capture: frames are claimed");
    const std::size_t skipped = app.ended.size();
    app.uncaptured_release[2] = true;
    app.Frame(4000us);
    app.Run(200ms);
    Check(app.ended[skipped].route == FrameGenQuadRoute::kUncaptured,
          "latest capture: a view whose latest release was not captured is not claimed");
    Check(app.ended[skipped - 1].route == FrameGenQuadRoute::kClaimed &&
              app.ended[skipped + 1].route == FrameGenQuadRoute::kClaimed &&
              app.Routed(FrameGenQuadRoute::kClaimed, skipped + 1) == app.ended.size() - skipped - 1,
          "latest capture: the frames either side are claimed");
    Check(presenter.Status().quad_setups == 1 && runtime.not_stereo == 0, "latest capture: set up from it once");
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, "latest capture: calls stayed ordered");
}


// The canvas changes size (a live focus scale change): each eye's output
// image is made anew once, frames kept at the old size are not written
// again, and the old images stay (shown again meanwhile) until a frame is
// written into the new ones: no refresh shows nothing or a destroyed image.
void TestQuadOutputsResized() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    StartQuad(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::k2);
    QuadApp app(presenter, runtime);
    for (int i = 0; i < 3; ++i) app.Frame();
    app.Run(400ms);
    const std::size_t first = runtime.Submissions();
    const std::vector<XrSwapchain> old_outputs = runtime.Snapshot().back().swapchains;
    Check(ShowsFrameGenOutputs(runtime.Snapshot().back()), "resized: composing first");
    std::vector<std::pair<XrSwapchain, XrDuration>> waits;
    std::size_t destroyed_while_shown = 0;
    {
        // The first new eye takes part of the refresh and the second
        // times out. The presenter must retry that same image next time.
        std::scoped_lock lock(g_xr_mutex);
        g_output_wait = [&](XrSwapchain swapchain, XrDuration timeout) {
            if (std::find(old_outputs.begin(), old_outputs.end(), swapchain) != old_outputs.end() ||
                waits.size() >= 3) return XR_SUCCESS;
            waits.emplace_back(swapchain, timeout);
            if (waits.size() == 1) SleepPrecise(std::chrono::steady_clock::now() + 2ms);
            if (waits.size() == 2) return XR_TIMEOUT_EXPIRED;
            if (waits.size() == 3) {
                Check(g_images[swapchain].acquired.size() == 1 && g_releases[waits[0].first] == 0,
                      "resized: the first eye stays waited and neither eye is released or reacquired on timeout");
            }
            return XR_SUCCESS;
        };
        // An old output destroyed while the runtime's last frame names it.
        g_output_destroy = [&](XrSwapchain swapchain) {
            if (std::find(old_outputs.begin(), old_outputs.end(), swapchain) == old_outputs.end() ||
                runtime.log.empty()) return;
            const std::vector<XrSwapchain>& last = runtime.log.back().swapchains;
            destroyed_while_shown += std::find(last.begin(), last.end(), swapchain) != last.end() ? 1 : 0;
        };
    }
    app.canvas = {1400, 1300};
    app.Run(600ms);
    {
        std::scoped_lock lock(g_xr_mutex);
        g_output_wait = {};
        g_output_destroy = {};
        Check(destroyed_while_shown == 0,
              "resized: the old outputs are destroyed only once the runtime has a frame showing the new ones (" +
                  std::to_string(destroyed_while_shown) + " while still shown)");
        Check(waits.size() == 3 && waits[0].first != waits[1].first && waits[1].first == waits[2].first,
              "resized: only the timed-out eye is waited again");
        Check(waits[0].second <= kPeriod && waits[1].second >= 0 && waits[1].second <= kPeriod - 1'000'000 &&
                  waits[2].second == 0,
              "resized: the eyes share one refresh of wait time, then the held image is polled");
        Check(g_creates == 4 && g_create_sizes[2].first == 1400 && g_create_sizes[3].second == 1300,
              "resized: each eye's output is made anew once, at the new size (" + std::to_string(g_creates) + " made)");
        Check(std::count(g_destroyed.begin(), g_destroyed.end(), old_outputs[0]) == 1 &&
                  std::count(g_destroyed.begin(), g_destroyed.end(), old_outputs[1]) == 1,
              "resized: the old outputs are destroyed");
    }
    const auto log = runtime.Snapshot();
    std::size_t shown = 0;
    for (std::size_t i = first; i < log.size(); ++i) shown += log[i].layers == 1 && log[i].swapchains.size() == 2 ? 1 : 0;
    Check(shown == log.size() - first, "resized: every refresh shows two views (" + std::to_string(shown) + " of " +
                                           std::to_string(log.size() - first) + ")");
    Check(ShowsFrameGenOutputs(log.back()) && log.back().swapchains != old_outputs,
          "resized: refreshes show the new outputs");
    Check(!runtime.used_destroyed && runtime.mismatched_images == 0 && runtime.not_stereo == 0,
          "resized: never a destroyed image, every image matching its views");
    std::size_t old_after_new = 0;
    {
        std::scoped_lock lock(gpu.syntheses_mutex);
        bool resized = false;
        for (const GpuLog::Composed& entry : gpu.composed) {
            resized = resized || entry.composition.output.width == 1400;
            old_after_new += resized && entry.composition.output.width != 1400 ? 1 : 0;
        }
    }
    Check(old_after_new == 0, "resized: frames of the old size are not written again (" +
                                  std::to_string(old_after_new) + ")");
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, "resized: calls stayed ordered");
}

// A 2x stereo game can supply a successful analysis between each refusal.
// Only a complete output write resolves a persistent output failure.
void TestStereoJitOutputReleasePause() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    std::unique_ptr<App> owned;
    App* app = nullptr;
    StartJit(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::k2, app, runtime, owned);
    presenter.SetRetryPolicy(300ms, 1);
    app->eye_speed = 0.5;
    for (int i = 0; i < 12; ++i) app->Frame();
    const auto warm = runtime.Snapshot();
    const auto generated = std::find_if(warm.rbegin(), warm.rend(), [](const Submission& entry) {
        return entry.swapchains.size() == 2 && !IsAppImage(entry.swapchains);
    });
    Check(generated != warm.rend(), "stereo JIT release: generated a complete pair first");
    for (const bool persistent : {false, true}) {
        const auto before = presenter.Status();
        RefusedOutputRelease fault{runtime, generated->swapchains[1], persistent ? 100000 : 2};
        {
            std::scoped_lock lock(g_xr_mutex);
            g_output_release = [&](XrSwapchain chain) {
                const XrResult released = fault(chain);
                if (XR_FAILED(released)) gpu.hold_outputs = true;
                return released;
            };
        }
        const unsigned strikes = persistent ? 3 : 2;
        for (unsigned strike = 1; strike <= strikes; ++strike) {
            gpu.hold_outputs = false;
            for (int i = 0; i < 12 && presenter.Status().failures < before.failures + strike; ++i) app->Frame();
            const auto status = presenter.Status();
            Check(status.failures == before.failures + strike, "stereo JIT release: one failure per refusal");
            if (strike == 3) {
                Check(status.state == FrameGenState::kPaused && status.retry_pending,
                      "stereo JIT release: the third refusal pauses despite a successful analysis between refusals");
            } else {
                Check(status.state == FrameGenState::kActive, "stereo JIT release: one or two refusals stay active");
                const int analyzed = gpu.analyzes;
                for (int i = 0; i < 12 && gpu.analyzes == analyzed; ++i) app->Frame();
                Check(gpu.analyzes > analyzed, "stereo JIT release: another game frame analyzed while release is pending");
            }
        }
        {
            std::scoped_lock lock(g_xr_mutex);
            fault.remaining = 0;
        }
        gpu.hold_outputs = false;
        for (int i = 0; i < 120; ++i) {
            app->Frame();
            std::scoped_lock lock(g_xr_mutex);
            const auto& entry = runtime.log.back();
            if (fault.recovered && entry.swapchains == generated->swapchains &&
                entry.releases[1] > fault.prior_releases + 1) break;
        }
        {
            std::scoped_lock lock(g_xr_mutex);
            g_output_release = {};
            fault.CheckSubmissions();
        }
        Check(presenter.Status().state == FrameGenState::kActive && presenter.Status().threaded,
              "stereo JIT release: generation recovered on the same outputs");
    }
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation && runtime.mismatched_images == 0,
          "stereo JIT release: calls stayed ordered and every eye image matches its submitted pose");
}

// The first eye's new image is already the one visible to xrEndFrame
// when the second release fails on the same outputs used last refresh.
void TestJitOutputReleaseRefusal() {
    for (bool persistent : {false, true}) {
        FrameGenPresenter presenter;
        GpuLog gpu;
        Runtime runtime;
        runtime.paced = true;
        StartQuad(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::k2);
        presenter.SetQuadDecline(300ms, 300ms);
        QuadApp app(presenter, runtime);
        for (int i = 0; i < 3; ++i) app.Frame();
        app.Run(400ms);
        const auto last = runtime.Snapshot().back();
        Check(ShowsFrameGenOutputs(last), "JIT release: presented a complete pair before the refusal");
        RefusedOutputRelease fault{runtime, last.swapchains[1], persistent ? 100000 : 2};
        {
            std::scoped_lock lock(g_xr_mutex);
            g_output_release = std::ref(fault);
        }
        if (persistent) {
            app.Run(2000ms, 4000us, [&] {
                const auto status = presenter.Status();
                return status.quad_declining && !status.threaded;
            });
            const auto status = presenter.Status();
            Check(status.quad_declining && !status.threaded, "JIT release: repeated refusal returns quad views to the layer");
            std::scoped_lock lock(g_xr_mutex);
            Check(!fault.recovered && fault.attempts >= 10, "JIT release: the stopped run still owns the refused image");
            fault.remaining = 0;
        }
        // Also exercise recovery across a stopped compositor whose cleanup
        // was refused. Wait for a complete new pair to reach the runtime.
        app.Run(2000ms, 4000us, [&] {
            std::scoped_lock lock(g_xr_mutex);
            const auto& entry = runtime.log.back();
            return fault.recovered && entry.swapchains == last.swapchains && entry.releases[1] > fault.prior_releases + 1;
        });
        {
            std::scoped_lock lock(g_xr_mutex);
            g_output_release = {};
            fault.CheckSubmissions();
        }
        presenter.Stop();
        Check(!runtime.ordering_violation && !g_release_violation && runtime.mismatched_images == 0 &&
                  runtime.not_stereo == 0 && !runtime.used_destroyed,
              "JIT release: calls stayed ordered and both eyes show the images written for their poses");
    }
}

// Frames the layer composes one after another (the claim finds every frame
// busy for a while) at 3x, interpolating: each is released into the layer's
// compositor outputs as it ends, a lead of refreshes before its own, so the
// refreshes after a frame's own, which still choose it (the nearer of two
// frames shown as they are), would show the next one's image there with its
// views. Such a refresh shows the next frame instead, early, with its own
// views: no image is ever shown with another frame's views, and nothing
// steps back.
void TestQuadAsIsShowsNewestImage() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    StartQuad(presenter, gpu, FrameGenSynthesisMode::kInterpolate, FrameGenMultiplier::k3);
    QuadApp app(presenter, runtime);
    for (int i = 0; i < 3; ++i) app.Frame();
    app.Run(400ms);
    Check(presenter.Status().quad, "as is newest: composing quad views first");
    const std::size_t first = runtime.Submissions();
    app.force = FrameGenQuadRoute::kBusy;
    app.Run(700ms);
    app.force.reset();
    app.Run(200ms);
    const FrameGenStatus status = presenter.Status();
    const auto log = runtime.Snapshot();
    std::size_t as_is = 0;
    for (std::size_t i = first; i < log.size(); ++i) as_is += ShowsComposedOutputs(log[i]) ? 1 : 0;
    Check(as_is > 30, "as is newest: the frames the layer composed are shown (" + std::to_string(as_is) + ")");
    Check(runtime.mismatched_images == 0, "as is newest: no frame the layer composed is shown with another's views (" +
                                              std::to_string(runtime.mismatched_images.load()) + " mismatched)");
    Check(StepsBack(runtime, first) == 0, "as is newest: nothing older is shown after anything newer");
    Check(runtime.discarded <= static_cast<int>(status.stale_skipped) && runtime.not_stereo == 0,
          "as is newest: refreshes left to the runtime are the ones counted, two views each");
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, "as is newest: calls stayed ordered");
}

// A runtime that shows a blank refresh for a frame begun and never ended
// (PimaxXR 0.4.4: its submission thread completes the PVR frame left out with
// one disabled layer, then waits a refresh more; pimax-openxr frame.cpp
// asyncSubmissionThread). Interpolating at 3x, frames the layer composes
// alternate with claimed frames whose writes fail: a refresh with nothing
// written finds the frame last shown as it is no longer current (the next
// one the layer composed is in its images) with a frame to write between
// them, and was left open (the runtime shows its last frame again, but this
// one a blank refresh). Told about the runtime, the presenter shows the next
// frame the layer composed there instead: no frame is left open, and no image
// is shown with another frame's views. FG_TEST_BLANKS_OFF=1 leaves it
// untold (the refreshes left open are counted, and the test fails).
void TestQuadNoOpenFrameOnBlankingRuntime() {
    const bool told = !std::getenv("FG_TEST_BLANKS_OFF");
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    StartQuad(presenter, gpu, FrameGenSynthesisMode::kInterpolate, FrameGenMultiplier::k3);
    presenter.SetRuntimeBlanksOpenFrames(told);
    presenter.SetQuadDecline(3000ms, 3000ms);
    QuadApp app(presenter, runtime);
    for (int i = 0; i < 3; ++i) app.Frame();
    app.Run(400ms);
    Check(presenter.Status().quad, "blanking runtime: composing quad views first");
    const std::size_t first = runtime.Submissions();
    const int open_before = runtime.discarded;
    const auto start = std::chrono::steady_clock::now();
    for (int i = 0; std::chrono::steady_clock::now() - start < 1500ms; ++i) {
        // The layer composes every second frame; the claimed frame after
        // each fails to be written.
        app.force = i % 4 == 0 || i % 4 == 2 ? std::optional<FrameGenQuadRoute>(FrameGenQuadRoute::kBusy) : std::nullopt;
        gpu.compose_fail = i % 4 == 1;
        app.Frame(4000us);
    }
    gpu.compose_fail = false;
    app.force.reset();
    app.Run(100ms);
    const FrameGenStatus status = presenter.Status();
    const int left_open = runtime.discarded - open_before;
    std::cerr << "  blanking runtime (" << (told ? "told" : "untold") << "): " << left_open << " refreshes left open, "
              << status.stale_skipped << " stale, " << status.stale_shown_ahead << " shown with a later frame, "
              << StepsBack(runtime, first) << " steps back, " << runtime.mismatched_images << " mismatched, "
              << gpu.compose_failures << " failed writes" << std::endl;
    Check(gpu.compose_failures >= 5, "blanking runtime: writes failed (" + std::to_string(gpu.compose_failures.load()) + ")");
    Check(left_open == 0, "blanking runtime: no refresh is left open (" + std::to_string(left_open) + ")");
    Check(runtime.mismatched_images == 0 && runtime.not_stereo == 0 && !runtime.used_destroyed,
          "blanking runtime: images matching their views, two views each, nothing destroyed");
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, "blanking runtime: calls stayed ordered");
}

// A refresh nothing can be written for shows again what was submitted last:
// after a claimed frame written, then a frame the layer composed shown as it
// is, a claimed frame whose write fails shows the composed frame again (its
// images still the newest), never the older written one.
void TestQuadFailedWriteRepeatsLastShown() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    StartQuad(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::k2);
    QuadApp app(presenter, runtime);
    for (int i = 0; i < 3; ++i) app.Frame();
    app.Run(400ms);
    const std::size_t first = runtime.Submissions();
    const auto start = std::chrono::steady_clock::now();
    for (int i = 0; std::chrono::steady_clock::now() - start < 1200ms; ++i) {
        // Every fifth frame the layer composes; the frame after it, and its
        // refreshes, cannot be written (two refreshes, never ten in a row).
        app.force = i % 5 == 3 ? std::optional<FrameGenQuadRoute>(FrameGenQuadRoute::kBusy) : std::nullopt;
        gpu.compose_fail = i % 5 == 4 || i % 5 == 0;
        app.Frame(4000us);
    }
    gpu.compose_fail = false;
    app.force.reset();
    app.Run(100ms);
    const FrameGenStatus status = presenter.Status();
    Check(gpu.compose_failures > 10, "failed write: writes failed (" + std::to_string(gpu.compose_failures.load()) + ")");
    Check(status.quad_write_declines == 0 && status.quad, "failed write: composing goes on");
    Check(StepsBack(runtime, first) == 0, "failed write: a failed write never shows an older frame again");
    Check(runtime.mismatched_images == 0 && runtime.not_stereo == 0, "failed write: images matching their views");
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, "failed write: calls stayed ordered");
}

// Output images replaced (a canvas size change) are kept while the last
// frame written shows them, but no longer once the presenter thread stops:
// writing into the new ones failing, Frame Generation stands by, and the
// old images (headset resolution) are destroyed, never submitted again.
void TestQuadRetiredOutputsFreed() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    StartQuad(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::k2);
    presenter.SetQuadDecline(3000ms, 3000ms);
    QuadApp app(presenter, runtime);
    for (int i = 0; i < 3; ++i) app.Frame();
    app.Run(400ms);
    const std::vector<XrSwapchain> old_outputs = runtime.Snapshot().back().swapchains;
    Check(ShowsFrameGenOutputs(runtime.Snapshot().back()), "retired: composing first");
    {
        // The new images are never handed back.
        std::scoped_lock lock(g_xr_mutex);
        g_wait_timeouts_on_create = 1000000;
    }
    app.canvas = {1400, 1300};
    app.Run(2000ms, 4000us, [&] {
        const FrameGenStatus status = presenter.Status();
        return status.quad_declining && !status.threaded;
    });
    const FrameGenStatus status = presenter.Status();
    std::size_t destroyed = 0;
    {
        std::scoped_lock lock(g_xr_mutex);
        g_wait_timeouts = 0;
        for (const XrSwapchain output : old_outputs) {
            destroyed += static_cast<std::size_t>(std::count(g_destroyed.begin(), g_destroyed.end(), output));
        }
    }
    Check(status.quad_declining && !status.threaded, "retired: writes failing, Frame Generation stands by");
    Check(destroyed == 2, "retired: standing by, the replaced output images are destroyed (" + std::to_string(destroyed) +
                              " of 2)");
    app.Run(200ms);
    Check(!runtime.used_destroyed && runtime.not_stereo == 0, "retired: a destroyed image is never submitted");
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, "retired: calls stayed ordered");
}

// The headset taken off (the runtime's waits say shouldRender false) while
// quad views are composed under Dynamic: nothing is written while the
// runtime does not render (writes that would fail say nothing about
// writing), its refreshes say nothing about what generation adds, and
// claims resume at once afterwards. Once with a game that renders anyway,
// once with one ending its frames without layers.
void TestQuadHeadsetOffBreak() {
    for (const bool layers : {true, false}) {
        const std::string name = layers ? "headset off (rendering)" : "headset off (no layers)";
        FrameGenPresenter presenter;
        GpuLog gpu;
        Runtime runtime;
        runtime.paced = true;
        StartQuad(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::kDynamic);
        presenter.SetDynamicPolicy(GuardDynamic());
        QuadApp app(presenter, runtime);
        const auto works = QuadTicks(runtime, {1, 2, 2});
        auto composing = [&] {
            const FrameGenStatus status = presenter.Status();
            return status.threaded && status.quad && !status.standby;
        };
        app.RunWorks(3000ms, works, composing);
        Check(composing(), name + ": composing under Dynamic");
        app.RunWorks(400ms, works);
        const int composes = gpu.compose_calls;
        runtime.should_render = false;
        gpu.compose_fail = true; // writing would fail now
        app.no_layers = !layers;
        app.RunWorks(1200ms, works);
        const int during = gpu.compose_calls - composes;
        runtime.should_render = true;
        gpu.compose_fail = false;
        app.no_layers = false;
        const std::size_t resumed = app.ended.size();
        app.RunWorks(400ms, works);
        const FrameGenStatus status = presenter.Status();
        Check(during <= 2, name + ": nothing is written while the runtime does not render (" + std::to_string(during) +
                               " writes)");
        Check(status.quad_write_declines == 0, name + ": the break hands nothing back to the layer");
        Check(status.dynamic_stand_downs == 0 && composing(),
              name + ": the break stands nothing down (" + status.dynamic_reason + ")");
        Check(app.ended.size() > resumed + 5 && app.Routed(FrameGenQuadRoute::kClaimed, resumed + 2) ==
                                                    app.ended.size() - resumed - 2,
              name + ": claims resume within three frames");
        Check(runtime.not_stereo == 0 && runtime.mismatched_images == 0, name + ": two views, images matching them");
        presenter.Stop();
        Check(!runtime.ordering_violation && !g_release_violation, name + ": calls stayed ordered");
    }
}

// Quad views under Dynamic through its cycle: engaged, probed (the game,
// quantized to 0.8x standing by, runs about the refresh rate engaged),
// engaged again, then stood down by a fault (frames reaching the GPU late).
// Each engagement claims its frames from the first (nothing set up again,
// hardly a frame busy), and across every switch the runtime gets two views,
// each image with its own views, never an older frame after a newer one.
void TestQuadDynamicCycle() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    StartQuad(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::kDynamic);
    FrameGenDynamicPolicy policy = GuardDynamic();
    policy.probe_after = 500ms;
    policy.probe_max = 4s;
    presenter.SetDynamicPolicy(policy);
    QuadApp app(presenter, runtime);
    const auto quantized = JitterWork(runtime.period);
    app.RunWorks(4000ms, quantized, [&] { return presenter.Status().dynamic_probes >= 1; });
    Check(presenter.Status().dynamic_probes == 1 && presenter.Status().dynamic_engagements == 1,
          "quad dynamic: engaged, then probed (" + std::to_string(presenter.Status().dynamic_engagements) +
              " engagements, " + std::to_string(presenter.Status().dynamic_stand_downs) + " stand-downs: " +
              presenter.Status().dynamic_reason + "; " + std::to_string(presenter.Status().app_fps) + " fps, " +
              std::to_string(presenter.Status().distinct_fps) + " distinct)");
    app.RunWorks(3000ms, quantized, [&] {
        const FrameGenStatus status = presenter.Status();
        return status.dynamic_engagements >= 2 && status.threaded && status.quad;
    });
    Check(presenter.Status().dynamic_engagements == 2 && presenter.Status().quad, "quad dynamic: engaged again");
    app.RunWorks(300ms, quantized);
    gpu.capture_lag = 150ms;
    app.RunWorks(4000ms, quantized, [&] { return presenter.Status().dynamic_stand_downs >= 1; });
    gpu.capture_lag = 0us;
    app.RunWorks(300ms, quantized);
    const FrameGenStatus status = presenter.Status();
    Check(status.dynamic_stand_downs == 1 && status.standby &&
              status.dynamic_reason.find("reached the GPU too late") != std::string::npos,
          "quad dynamic: a fault stands it down (" + status.dynamic_reason + ")");
    // Each engagement: the frames from its first claimed one to its last
    // one not composed by the layer for want of presenting.
    std::size_t engagements = 0;
    std::string off;
    for (std::size_t i = 0; i < app.ended.size();) {
        if (app.ended[i].route == FrameGenQuadRoute::kNotPresenting) {
            ++i;
            continue;
        }
        std::size_t end = i;
        std::size_t claimed = 0, uncaptured = 0, busy = 0;
        for (; end < app.ended.size() && app.ended[end].route != FrameGenQuadRoute::kNotPresenting; ++end) {
            claimed += app.ended[end].route == FrameGenQuadRoute::kClaimed ? 1 : 0;
            uncaptured += app.ended[end].route == FrameGenQuadRoute::kUncaptured ? 1 : 0;
            busy += app.ended[end].route == FrameGenQuadRoute::kBusy ? 1 : 0;
        }
        const std::size_t frames = end - i;
        ++engagements;
        if (uncaptured > 1 || busy * 50 > frames + 50 || claimed * 100 < frames * 95) {
            off += " engagement " + std::to_string(engagements) + ": " + std::to_string(claimed) + " claimed, " +
                   std::to_string(uncaptured) + " set up, " + std::to_string(busy) + " busy of " +
                   std::to_string(frames) + ";";
        }
        i = end;
    }
    Check(engagements == 2 && off.empty(), "quad dynamic: each engagement claims its frames (" +
                                               std::to_string(engagements) + " engagements;" + off + ")");
    Check(runtime.not_stereo == 0 && runtime.mismatched_images == 0, "quad dynamic: two views, images matching them");
    Check(StepsBack(runtime, 0) == 0, "quad dynamic: nothing older is shown after anything newer");
    Check(runtime.discarded <= static_cast<int>(status.stale_skipped), "quad dynamic: only counted refreshes left out");
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, "quad dynamic: calls stayed ordered");
}

// Quad views (composed per eye) with motion measured late, extrapolating:
// as TestJitStaleMotion, through SynthesizeComposedStale.
void TestQuadStaleMotion() {
    auto run = [](bool stale) {
        FrameGenPresenter presenter;
        GpuLog gpu;
        gpu.stale = stale;
        Runtime runtime;
        runtime.paced = true;
        StartQuad(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::k2);
        gpu.measure_lag = 35ms;
        QuadApp app(presenter, runtime);
        for (int i = 0; i < 3; ++i) app.Frame();
        app.Run(1200ms);
        const FrameGenStatus status = presenter.Status();
        presenter.Stop();
        Check(!runtime.ordering_violation && !g_release_violation && runtime.not_stereo == 0 &&
                  runtime.mismatched_images == 0,
              "quad stale motion: calls stayed ordered, two views, images matching them");
        Check(gpu.stale_wrong_motion == 0 && gpu.uncaptured_writes == 0 && gpu.unmeasured_moves == 0,
              "quad stale motion: the frame's previous, measured, from a captured frame");
        return status;
    };
    const FrameGenStatus stale = run(true);
    const FrameGenStatus unchanged = run(false);
    std::cerr << "  quad stale: " << stale.stale_motion << " stale, " << stale.unmeasured_copies
              << " unchanged; without: " << unchanged.unmeasured_copies << " unchanged" << std::endl;
    Check(unchanged.unmeasured_copies > 10 && unchanged.stale_motion == 0,
          "quad stale motion: a backend that cannot shows them unchanged (" +
              std::to_string(unchanged.unmeasured_copies) + ")");
    Check(stale.stale_motion > 10 && stale.unmeasured_copies * 4 < unchanged.unmeasured_copies,
          "quad stale motion: the previous real frame's motion moves them (" + std::to_string(stale.stale_motion) +
              " moved so, " + std::to_string(stale.unmeasured_copies) + " unchanged)");
}

// The backend keeps a real frame's images in a history ring: in a ring of
// three, once two newer frames were captured, the frame can no longer be
// moved (its previous images are gone), once three, not even shown. With a
// lead of four refreshes or more at 2x (frames reaching the GPU late), that
// is so by the refresh after a frame's own: such refreshes show its exact
// copy instead of asking the backend for what it no longer has (writes that
// would fail, and, composing quad views, hand them back to the layer).
// Quad views keep five (FrameGenHistoryRing), and so does a canvas where
// video memory allows (CanvasRingLocked): the same lead moves them. A
// canvas short of video memory keeps three.
void TestJitRingExhaustion() {
    enum class Case { kCanvas, kCanvasShortMemory, kQuad, kQuadRingOfThree };
    for (const Case test : {Case::kCanvas, Case::kCanvasShortMemory, Case::kQuad, Case::kQuadRingOfThree}) {
        const bool quad = test == Case::kQuad || test == Case::kQuadRingOfThree;
        const bool shallow = test == Case::kCanvasShortMemory || test == Case::kQuadRingOfThree;
        const std::string name = test == Case::kCanvas              ? "ring"
                                 : test == Case::kCanvasShortMemory ? "ring (video memory short)"
                                 : test == Case::kQuad              ? "ring (quad views)"
                                                                    : "ring (quad views, a ring of three)";
        FrameGenPresenter presenter;
        GpuLog gpu;
        gpu.capture_lag = 40ms;
        if (test == Case::kQuadRingOfThree) gpu.quad_ring = 3;
        if (test == Case::kCanvasShortMemory) gpu.memory_pressure = true;
        Runtime runtime;
        runtime.paced = true;
        FrameGenStatus status;
        if (quad) {
            StartQuad(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::k2);
            QuadApp app(presenter, runtime);
            for (int i = 0; i < 3; ++i) app.Frame();
            app.Run(1200ms);
            status = presenter.Status();
        } else {
            std::unique_ptr<App> owned;
            App* app = nullptr;
            StartJit(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::k2, app, runtime, owned);
            for (int i = 0; i < 3; ++i) app->Frame();
            RunWork(*app, 1200ms, kLightWork);
            status = presenter.Status();
        }
        if (std::getenv("FG_TEST_STATS")) {
            std::cerr << name << ": lead " << status.lead_slots << ", " << status.ring_exhausted << " ring exhausted, "
                      << Composed(gpu, [](const GpuLog::Composed& entry) {
                             return entry.mode == FrameGenSynthesisMode::kExtrapolate && entry.fraction > 0.0f;
                         })
                      << " composed moved\n";
        }
        Check(status.lead_slots >= 4, name + ": the lead grew (" + std::to_string(status.lead_slots) + ")");
        Check(gpu.ring_refusals == 0 && gpu.synthesis_failures == 0,
              name + ": nothing is asked of the backend it no longer has (" + std::to_string(gpu.ring_refusals.load()) +
                  " refused)");
        Check(status.quad_write_declines == 0, name + ": nothing is handed back to the layer");
        if (test == Case::kQuad) {
            const int moved = Composed(gpu, [](const GpuLog::Composed& entry) {
                return entry.mode == FrameGenSynthesisMode::kExtrapolate && entry.fraction > 0.0f;
            });
            Check(status.ring_exhausted <= 2 && moved > 30,
                  name + ": refreshes still move their frame (" + std::to_string(moved) + " moved, " +
                      std::to_string(status.ring_exhausted) + " found its images replaced)");
        } else if (!shallow) {
            Check(status.ring_exhausted <= 2 && status.generated > 30,
                  name + ": refreshes still move their frame (" + std::to_string(status.generated) + " generated, " +
                      std::to_string(status.ring_exhausted) + " found its images replaced)");
        } else {
            Check(status.ring_exhausted > 10, name + ": refreshes found their frame's images replaced (" +
                                                  std::to_string(status.ring_exhausted) + ")");
        }
        Check(runtime.mismatched_images == 0 && runtime.not_stereo == 0, name + ": images matching their views");
        presenter.Stop();
        Check(!runtime.ordering_violation && !g_release_violation, name + ": calls stayed ordered");
    }
}

// Quad views under Dynamic at the game's own rate (a real frame every one or
// two refreshes), its frames reaching the GPU late enough for a lead of four
// refreshes: by the refresh after a real frame's own, two newer ones were
// captured, and a ring of three (a canvas's) no longer holds its previous
// images. Quad views keep five (FrameGenHistoryRing): those refreshes still
// move it. With a ring of three they show its exact copy.
void TestQuadDynamicDeepRing() {
    for (const bool shallow : {false, true}) {
        const std::string name = shallow ? "quad own rate (a ring of three)" : "quad own rate";
        FrameGenPresenter presenter;
        GpuLog gpu;
        if (shallow) gpu.quad_ring = 3;
        Runtime runtime;
        runtime.paced = true;
        StartQuad(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::kDynamic);
        presenter.SetDynamicPolicy(GuardDynamic());
        if (shallow) {
            // A ring of three behind quad views is a mismatch the backend
            // cannot have (the presenter counts on five): the ring ceiling
            // would chase it down to Dynamic's floor of 3.
            FrameGenLeadPolicy policy;
            policy.ring_ceiling = false; // pins the lead policy's own moves; the ring ceiling has its own tests
            presenter.SetLeadPolicy(policy);
        }
        QuadApp app(presenter, runtime);
        const auto works = QuadTicks(runtime, {1, 2, 2});
        auto composing = [&] {
            const FrameGenStatus status = presenter.Status();
            return status.threaded && status.quad && !status.standby;
        };
        app.RunWorks(3000ms, works, composing);
        Check(composing(), name + ": composing under Dynamic");
        // Captured 14 ms after their release: a lead of four refreshes.
        gpu.capture_lag = 14ms;
        app.RunWorks(1000ms, works);
        const FrameGenStatus before = presenter.Status();
        auto moved = [&] {
            return Composed(gpu, [](const GpuLog::Composed& entry) {
                return entry.mode == FrameGenSynthesisMode::kExtrapolate && entry.fraction > 0.0f;
            });
        };
        const int moved_before = moved();
        const std::size_t first = runtime.Submissions();
        app.RunWorks(1500ms, works);
        const FrameGenStatus status = presenter.Status();
        const int refreshes = static_cast<int>(runtime.Submissions() - first);
        const int moved_during = moved() - moved_before;
        const int exhausted = static_cast<int>(status.ring_exhausted - before.ring_exhausted);
        const std::string counts = std::to_string(moved_during) + " moved, " + std::to_string(exhausted) +
                                   " found its images replaced of " + std::to_string(refreshes) + " refreshes; lead " +
                                   std::to_string(before.lead_slots) + " then " + std::to_string(status.lead_slots);
        if (std::getenv("FG_TEST_STATS")) std::cerr << name << ": " << counts << '\n';
        Check(before.lead_slots >= 4 && status.lead_slots >= 4 && composing(),
              name + ": composing at a lead of four refreshes or more (" + counts + ")");
        Check(gpu.ring_refusals == 0, name + ": nothing is asked of the backend it no longer has");
        if (shallow) {
            Check(exhausted > refreshes / 10, name + ": refreshes find their frame's images replaced (" + counts + ")");
        } else {
            Check(exhausted <= refreshes / 50 && moved_during > refreshes / 4,
                  name + ": refreshes between real frames move them (" + counts + ")");
        }
        Check(runtime.not_stereo == 0 && runtime.mismatched_images == 0, name + ": two views, images matching them");
        presenter.Stop();
        Check(!runtime.ordering_violation && !g_release_violation, name + ": calls stayed ordered");
    }
}

// Composing into new output images takes the backend a while the first time
// (it allocates under the GPU lock, which the game's releases also need):
// the game's frame is held once a session, not at every engagement (output
// images are kept while standing by).
void TestQuadComposeStallOnce() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    gpu.compose_first_delay = 60ms;
    Runtime runtime;
    runtime.paced = true;
    StartQuad(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::kDynamic);
    presenter.SetDynamicPolicy(GuardDynamic());
    QuadApp app(presenter, runtime);
    const auto works = QuadTicks(runtime, {1, 2, 2});
    auto composing = [&] {
        const FrameGenStatus status = presenter.Status();
        return status.threaded && status.quad && !status.standby;
    };
    app.RunWorks(3000ms, works, composing);
    app.RunWorks(500ms, works);
    Check(!presenter.Toggle(), "compose stall: turned off");
    app.RunWorks(300ms, works);
    Check(presenter.Toggle(), "compose stall: turned on");
    app.RunWorks(3000ms, works, composing);
    Check(composing() && presenter.Status().dynamic_engagements == 2, "compose stall: engaged twice");
    app.RunWorks(500ms, works);
    const std::size_t held = static_cast<std::size_t>(
        std::count_if(app.release_end_ms.begin(), app.release_end_ms.end(), [](double ms) { return ms > 45.0; }));
    Check(held <= 1, "compose stall: the game's frame is held at most once (" + std::to_string(held) + " times)");
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, "compose stall: calls stayed ordered");
}

// --- Runtime motion smoothing --------------------------------------------------------

constexpr const char* kHalvingLogged = "the runtime held Frame Generation's frames to every";
constexpr const char* kHalvingDetail = "Runtime holds frames to half rate: check its smoothing";
constexpr const char* kHalvingReason = "the runtime holds frames to half rate: check its smoothing";
constexpr const char* kHalvingStandDown = "the runtime holds frames to half rate";


// Research switches from %LOCALAPPDATA%\VectorXR\framegen-research.txt (a
// folder of this test's own, which the policy tests' process never sees):
// the OSD names them for the session that runs with them only, not once it
// stopped, nor for one without a backend; the log names each once per
// session (an earlier session in the process took it too), a session
// without a backend's too.
void TestResearchFileSessions() {
    const std::wstring local_before = _wgetenv(L"LOCALAPPDATA") ? _wgetenv(L"LOCALAPPDATA") : L"";
    const std::filesystem::path local = std::filesystem::temp_directory_path() /
                                        ("vectorxr-presenter-research-" + std::to_string(GetCurrentProcessId()));
    std::error_code ignored;
    std::filesystem::remove_all(local, ignored);
    _wputenv_s(L"LOCALAPPDATA", local.c_str());
    const std::filesystem::path file = local / "VectorXR" / "framegen-research.txt";
    std::filesystem::create_directories(file.parent_path(), ignored);
    {
        std::ofstream out(file, std::ios::binary);
        out << "VECTORXR_FRAMEGEN_ENGINE_CUTS=1\n";
    }
    SessionLog log("research-file");
    FrameGenPresenter presenter;
    GpuLog gpu;
    presenter.Start(kSession, nullptr, Dispatch(), log.logger.get(), nullptr,
                    [](const void*, std::string& error) -> std::unique_ptr<FrameGenGpu> {
                        error = "no device";
                        return nullptr;
                    });
    Check(!presenter.ResearchFileInUse(), "research file: not named for a session without a backend");
    presenter.Stop();
    StartPresenter(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, kFormat, kAppUsage, FrameGenMultiplier::k2,
                   log.logger.get());
    Check(presenter.ResearchFileInUse(), "research file: named for the session running with it");
    presenter.Stop();
    Check(!presenter.ResearchFileInUse(), "research file: not once that session stopped");
    std::filesystem::remove(file, ignored);
    StartPresenter(presenter, gpu, FrameGenSynthesisMode::kExtrapolate);
    Check(!presenter.ResearchFileInUse(), "research file: not for a session without it");
    presenter.Stop();
    _wputenv_s(L"LOCALAPPDATA", local_before.c_str());
    std::filesystem::remove_all(local, ignored);
    const std::vector<std::string> told = log.Lines("research switches from");
    Check(told.size() == 2 &&
              std::all_of(told.begin(), told.end(),
                          [](const std::string& line) { return line.find("VECTORXR_FRAMEGEN_ENGINE_CUTS=1.") != std::string::npos; }) &&
              log.Lines("VECTORXR_FRAMEGEN_ENGINE_CUTS=1 (research)").size() == 1,
          "research file: the switch logged for each session that read it, its effect for the session with a backend");
}

// A game's depth description is logged with every digit (Star Citizen's
// near plane hid behind one decimal), and again whenever it changes.
void TestDepthDescriptionLogged() {
    SessionLog log("depth-description");
    FrameGenPresenter presenter;
    GpuLog gpu;
    gpu.depth = true;
    Runtime runtime;
    StartPresenter(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, kFormat, kAppUsage, FrameGenMultiplier::k2,
                   log.logger.get());
    const XrSwapchain depth_chain = reinterpret_cast<XrSwapchain>(0x21);
    presenter.TrackSwapchain(depth_chain, 20, 1,
                             XR_SWAPCHAIN_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT);
    App app(presenter, runtime);
    app.depth.subImage.swapchain = depth_chain;
    app.depth.subImage.imageRect = {{0, 0}, {1200, 1200}};
    app.depth.minDepth = 0.0f;
    app.depth.maxDepth = 1.0f;
    app.depth.nearZ = 999999995904.0f; // reversed infinite, as Star Citizen sends it
    app.depth.farZ = 0.0125f;
    for (int i = 0; i < 8; ++i) app.Frame();
    app.depth.farZ = 0.025f;
    for (int i = 0; i < 8; ++i) app.Frame();
    presenter.Stop();

    const auto first = log.Lines("the game submits depth described as");
    Check(first.size() == 1 && first[0].find("nearZ=9.99999996e+11") != std::string::npos &&
              first[0].find("farZ=0.0125") != std::string::npos && first[0].find("depth 0x21") != std::string::npos &&
              first[0].find("region 1200x1200 at 0,0") != std::string::npos,
          "depth description: the first is logged with every digit (" +
              (first.empty() ? std::string("none") : first[0]) + ")");
    const auto changed = log.Lines("depth description changed to");
    Check(changed.size() == 1 && changed[0].find("farZ=0.025") != std::string::npos &&
              changed[0].find("1 change in") != std::string::npos,
          "depth description: a change is logged once (" + std::to_string(changed.size()) + " lines)");
}

// A long session's video memory, engagement by engagement. Each start of
// the presenter thread chooses a canvas's ring (CanvasRingLocked) while the
// backend keeps its views' history images from the run before, so the
// process's usage already includes them; the game's own share moves as a
// long session moves it. Five stay while there is room: counted once, where
// they were counted twice, and near that line five and three alternated
// from one start to the next, every history image replaced each time. Three
// once video memory is short, kept while usage hovers between the lines,
// and five again once it frees up. Every change is logged, and the
// summaries name the ring.
void TestCanvasRingAcrossEngagements() {
    SessionLog log("canvas-ring");
    constexpr std::uint64_t kBudget = 4ull << 30;
    // A slot of the App's two 1600x1600 views, as HistorySlotBytes estimates it.
    constexpr std::uint64_t kSlot = 2ull * 1600 * 1600 * 6;
    // The game's own share (the history held is on top) below which five
    // are chosen (the two extra slots and a tenth of the budget to spare),
    // and kept (a twentieth); counted twice, five were dropped from
    // kDoubleCounted on.
    constexpr std::uint64_t kGrowBelow = kBudget - kBudget / 10 - 5 * kSlot;
    constexpr std::uint64_t kKeepBelow = kBudget - kBudget / 20 - 5 * kSlot;
    constexpr std::uint64_t kDoubleCounted = kBudget - kBudget / 10 - 7 * kSlot;
    static_assert(kDoubleCounted < kGrowBelow && kGrowBelow < kKeepBelow);
    struct Phase {
        const char* what;
        std::uint64_t game;
        std::uint8_t ring;
        int engagements;
    };
    const Phase phases[] = {
        {"room", kBudget / 2, 5, 2},
        {"five counted once", (kDoubleCounted + kGrowBelow) / 2, 5, 4},
        {"between the lines, five held", (kGrowBelow + kKeepBelow) / 2, 5, 3},
        {"video memory grown past keeping", kKeepBelow + kSlot, 3, 2},
        {"between the lines, three held", (kGrowBelow + kKeepBelow) / 2, 3, 3},
        {"freed", kBudget / 2, 5, 2},
    };
    FrameGenPresenter presenter;
    GpuLog gpu;
    gpu.memory_budget = kBudget;
    gpu.memory_game = phases[0].game;
    Runtime runtime;
    runtime.paced = true;
    std::unique_ptr<App> owned;
    App* app = nullptr;
    StartJit(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::k2, app, runtime, owned,
             log.logger.get());
    presenter.SetSummaryInterval(150ms);
    for (int i = 0; i < 3; ++i) app->Frame();
    // Presenting from its thread, with a few frames analyzed since `from`.
    const auto analyzed = [&](int from) {
        const auto ready = [&] { return presenter.Status().threaded && gpu.analyzes - from >= 6; };
        RunWork(*app, 3000ms, kLightWork, [&](const XrFrameState&) { return ready(); });
        return ready();
    };
    Check(analyzed(0), "canvas ring: engaged");
    int ring = gpu.canvas_ring;
    Check(ring == 5, "canvas ring: five with room (" + std::to_string(ring) + ")");
    int changes = 0;
    for (const Phase& phase : phases) {
        gpu.memory_game = phase.game;
        for (int i = 0; i < phase.engagements; ++i) {
            const std::string name = std::string("canvas ring, ") + phase.what + " (engagement " + std::to_string(i + 1) + ")";
            const int replacements = gpu.history_replacements;
            Check(!presenter.Toggle(), name + ": turned off");
            RunWork(*app, 100ms, kLightWork);
            Check(presenter.Toggle(), name + ": turned on");
            Check(analyzed(gpu.analyzes), name + ": presents from its thread again");
            const int chosen = gpu.canvas_ring;
            Check(chosen == phase.ring, name + ": keeps " + std::to_string(phase.ring) + " real frames (" +
                                            std::to_string(chosen) + ")");
            // The views' images are replaced only when the ring changes: once per view.
            const int replaced = gpu.history_replacements - replacements;
            Check(replaced == (chosen != ring ? 2 : 0),
                  name + ": history images replaced only for a new ring (" + std::to_string(replaced) + ")");
            changes += chosen != ring ? 1 : 0;
            ring = chosen;
        }
    }
    Check(changes == 2, "canvas ring: changed twice over the session (" + std::to_string(changes) + ")");
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, "canvas ring: calls stayed ordered");

    const auto first = log.Lines("Frame Generation keeps the last 5 real frames");
    const auto short_of_memory = log.Lines("Frame Generation now keeps the last 3 real frames");
    const auto freed = log.Lines("Frame Generation now keeps the last 5 real frames");
    Check(first.size() == 1 && short_of_memory.size() == 1 && freed.size() == 1,
          "canvas ring: the first choice and each change are logged once (" + std::to_string(first.size()) + ", " +
              std::to_string(short_of_memory.size()) + ", " + std::to_string(freed.size()) + ")");
    Check(!short_of_memory.empty() && short_of_memory[0].find("video memory is short: usage ") != std::string::npos,
          "canvas ring: a drop to three says video memory is short (" +
              (short_of_memory.empty() ? std::string("none") : short_of_memory[0]) + ")");
    bool five = false, three = false;
    for (const std::string& line : log.Lines("threaded=1")) {
        five = five || line.find(", ring=5,") != std::string::npos;
        three = three || line.find(", ring=3,") != std::string::npos;
    }
    Check(five && three, "canvas ring: the summaries name the ring in use");
}

// A recording that fails frees every view's history (the Direct3D 12
// backend rebuilds its views), so the run after the pause holds none: its
// ring is chosen as for images made anew, with a tenth of the budget to
// spare, not kept as if five were still held (two slots and a twentieth of
// the budget short).
void TestCanvasRingAfterAFailedRecording() {
    SessionLog log("canvas-ring-failure");
    constexpr std::uint64_t kBudget = 4ull << 30;
    // The game's share once five are held: they still fit with a twentieth
    // to spare, but five made anew do not with a tenth.
    constexpr std::uint64_t kGame = kBudget - kBudget / 10;
    FrameGenPresenter presenter;
    GpuLog gpu;
    gpu.memory_budget = kBudget;
    gpu.memory_game = kBudget / 2;
    gpu.fail_frees = true;
    Runtime runtime;
    runtime.paced = true;
    std::unique_ptr<App> owned;
    App* app = nullptr;
    StartJit(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::k2, app, runtime, owned,
             log.logger.get());
    // A retry after a delay, as a session's: the presenter thread leaves
    // while paused, and the retry starts it again (choosing its ring).
    presenter.SetRetryPolicy(300ms, 3);
    for (int i = 0; i < 3; ++i) app->Frame();
    const auto analyzed = [&](int from) {
        const auto ready = [&] { return presenter.Status().threaded && gpu.analyzes - from >= 6; };
        RunWork(*app, 3000ms, kLightWork, [&](const XrFrameState&) { return ready(); });
        return ready();
    };
    Check(analyzed(0) && gpu.canvas_ring == 5, "failed recording: five with room (" +
                                                   std::to_string(gpu.canvas_ring.load()) + ")");
    gpu.memory_game = kGame;
    gpu.fail = true;
    RunWork(*app, 3000ms, kLightWork,
            [&](const XrFrameState&) { return presenter.Status().state == FrameGenState::kPaused; });
    gpu.fail = false;
    Check(presenter.Status().state == FrameGenState::kPaused && gpu.history_bytes == 0,
          "failed recording: paused, the history freed");
    RunWork(*app, 3000ms, kLightWork, [&](const XrFrameState&) { return !presenter.Status().threaded; });
    Check(!presenter.Status().threaded && presenter.Status().state == FrameGenState::kPaused,
          "failed recording: paused, the presenter thread left");
    Check(analyzed(gpu.analyzes), "failed recording: the automatic retry presents from its thread again");
    Check(gpu.canvas_ring == 3, "failed recording: the next run keeps three, its history made anew (" +
                                    std::to_string(gpu.canvas_ring.load()) + ")");
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, "failed recording: calls stayed ordered");
}

// A long session's pauses, far apart (a runtime rejecting a frame after a
// recenter, GPU failures under a loading screen): each retries by itself.
// The automatic retries were the session's, so the pause after the last
// one stayed paused until a toggle, however late it came. They come back
// once the last pause is long enough ago (SetRetryPolicy); pauses close
// together still stop at the limit.
void TestRetriesRestoredAfterQuietStretch() {
    SessionLog log("retries-restored");
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    StartPresenter(presenter, gpu, FrameGenSynthesisMode::kInterpolate, kFormat, kAppUsage, FrameGenMultiplier::k2,
                   log.logger.get());
    presenter.SetRetryPolicy(0ms, 1, 300ms);
    App app(presenter, runtime);
    for (int i = 0; i < 5; ++i) app.Frame();
    Check(presenter.Status().state == FrameGenState::kActive, "retries: engaged");
    // GPU failures pause; the retry re-engages once they stop.
    const auto pause_and_recover = [&](const std::string& name) {
        gpu.fail = true;
        for (int i = 0; i < 3; ++i) app.Frame();
        const FrameGenStatus paused = presenter.Status();
        gpu.fail = false;
        Check(paused.state == FrameGenState::kPaused && paused.retry_pending,
              name + ": paused with a retry pending (" + std::string(ToString(paused.state)) + ")");
        for (int i = 0; i < 5; ++i) app.Frame();
        Check(presenter.Status().state == FrameGenState::kActive, name + ": the automatic retry re-engages");
    };
    const auto quiet = [&](std::chrono::milliseconds duration) {
        const auto start = std::chrono::steady_clock::now();
        while (std::chrono::steady_clock::now() - start < duration) {
            app.Frame();
            std::this_thread::sleep_for(4ms);
        }
    };
    constexpr int kPauses = 6;
    for (int pause = 1; pause <= kPauses; ++pause) {
        pause_and_recover("retries, pause " + std::to_string(pause) + " of a long session");
        quiet(400ms);
    }
    // Two pauses close together: the second finds the attempt spent.
    pause_and_recover("retries, the first of two close pauses");
    gpu.fail = true;
    for (int i = 0; i < 3; ++i) app.Frame();
    gpu.fail = false;
    Check(presenter.Status().state == FrameGenState::kPaused && !presenter.Status().retry_pending,
          "retries: a second pause soon after stays paused; retries are still bounded");
    for (int i = 0; i < 4; ++i) {
        Check(app.Frame().predictedDisplayPeriod == kPeriod, "retries: a paused session passes through");
    }
    Check(presenter.Status().state == FrameGenState::kPaused, "retries: no attempt comes back while it stays paused");
    Check(presenter.Toggle() && presenter.Status().state == FrameGenState::kWaiting, "retries: the toggle still retries");
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, "retries: calls stayed ordered");

    const auto restored = log.Lines("a later pause retries by itself again");
    const auto retried = log.Lines("Frame Generation retrying after a pause (1 of 1)");
    Check(restored.size() == kPauses && retried.size() == kPauses + 1,
          "retries: restored after each quiet stretch (" + std::to_string(restored.size()) + " restored, " +
              std::to_string(retried.size()) + " retried)");
}

// The quiet stretch that gives the retries back counts from when Frame
// Generation runs again, not from when it paused: a pause that stays paused
// (its retries spent) for longer than the stretch, then a toggle, must not
// hand back every retry at once, nor log that it ran all that while.
void TestRetriesNotRestoredByALongPause() {
    SessionLog log("retries-long-pause");
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    StartPresenter(presenter, gpu, FrameGenSynthesisMode::kInterpolate, kFormat, kAppUsage, FrameGenMultiplier::k2,
                   log.logger.get());
    presenter.SetRetryPolicy(0ms, 1, 1000ms);
    App app(presenter, runtime);
    for (int i = 0; i < 5; ++i) app.Frame();
    Check(presenter.Status().state == FrameGenState::kActive, "long pause: engaged");
    const auto fail = [&] {
        gpu.fail = true;
        for (int i = 0; i < 3; ++i) app.Frame();
        gpu.fail = false;
    };
    // The retry is spent on a first pause; a second soon after stays paused.
    fail();
    for (int i = 0; i < 5; ++i) app.Frame();
    Check(presenter.Status().state == FrameGenState::kActive, "long pause: the automatic retry re-engages");
    fail();
    Check(presenter.Status().state == FrameGenState::kPaused && !presenter.Status().retry_pending,
          "long pause: a second pause soon after stays paused");
    // Paused for longer than the quiet stretch, then the player toggles it on.
    const auto paused = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() - paused < 1200ms) {
        app.Frame();
        std::this_thread::sleep_for(4ms);
    }
    Check(presenter.Toggle() && presenter.Status().state == FrameGenState::kWaiting, "long pause: the toggle retries");
    for (int i = 0; i < 5; ++i) app.Frame();
    Check(presenter.Status().state == FrameGenState::kActive, "long pause: re-engaged after the toggle");
    // Failing again within the stretch: the retry is still spent.
    fail();
    const FrameGenStatus again = presenter.Status();
    Check(again.state == FrameGenState::kPaused && !again.retry_pending,
          "long pause: soon after the toggle a pause stays paused (" + std::string(ToString(again.state)) +
              (again.retry_pending ? ", retry pending" : "") + ")");
    presenter.Stop();
    Check(log.Lines("a later pause retries by itself again").empty(),
          "long pause: no retries are given back for time spent paused");
    Check(!runtime.ordering_violation && !g_release_violation, "long pause: calls stayed ordered");
}

// Dynamic's summaries say how long the next stand-down passes frames
// straight through (doubling after short engagements), how many there
// were, and how many automatic retries are spent.
void TestDynamicSummaryShowsHold() {
    SessionLog log("dynamic-hold");
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    std::unique_ptr<App> owned;
    App* app = nullptr;
    StartJit(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::kDynamic, app, runtime, owned,
             log.logger.get());
    presenter.SetDynamicPolicy(GuardDynamic());
    presenter.SetSummaryInterval(150ms);
    EngageDynamic(presenter, *app, "dynamic hold");
    RunWork(*app, 400ms, kLightWork);
    // Motion never measured: the guard stands down, soon after engaging.
    gpu.measure_lag = 1s;
    RunTicks(*app, 3000ms, {3}, [&](const XrFrameState&) { return presenter.Status().standby; });
    gpu.measure_lag = 0us;
    Check(presenter.Status().dynamic_stand_downs == 1, "dynamic hold: the guard stood down");
    RunTicks(*app, 500ms, {3});
    presenter.Stop();

    // GuardDynamic holds 0.6 s, doubled to 1.2 s by a stand-down soon after engaging.
    bool before = false, doubled = false, counted = false, retries = false;
    for (const std::string& line : log.Lines("standDownHoldS=")) {
        const auto value = [&](const std::string& text) { return line.find(text) != std::string::npos; };
        before = before || (value(", standDowns=0") && value(", standDownHoldS=0.6"));
        doubled = doubled || (value(", standDowns=1") && value(", standDownHoldS=1.2"));
        counted = counted || value(", standDowns=1");
        retries = retries || value(", autoRetries=0/3");
    }
    Check(before, "dynamic hold: the summaries name the next stand-down's hold");
    Check(doubled && counted, "dynamic hold: a stand-down soon after engaging doubles it, and is counted");
    Check(retries, "dynamic hold: the summaries say how many automatic retries are spent");
}

// The game's view sizes are logged as they change: each change replaces
// Frame Generation's images for its views (a wait for the GPU and a
// reallocation), so a game varying them every frame (dynamic resolution)
// shows. The first lines say each change; then a line at most every 5 s
// counts the changes between.
void TestViewExtentChangesLogged() {
    SessionLog log("view-extents");
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    StartPresenter(presenter, gpu, FrameGenSynthesisMode::kInterpolate, kFormat, kAppUsage, FrameGenMultiplier::k2,
                   log.logger.get());
    App app(presenter, runtime);
    for (int i = 0; i < 6; ++i) app.Frame();
    app.views[0].subImage.imageRect.extent.width = 1500;
    for (int i = 0; i < 6; ++i) app.Frame();
    app.views[0].subImage.imageRect.extent.width = 1600;
    for (int i = 0; i < 6; ++i) app.Frame();
    // Dynamic resolution: another size every frame.
    for (int i = 0; i < 60; ++i) {
        app.views[0].subImage.imageRect.extent.width = 1200 + 4 * i;
        app.views[1].subImage.imageRect.extent.width = 1200 + 4 * i;
        app.Frame();
    }
    presenter.Stop();

    const auto first = log.Lines("Frame Generation: the game's views are ");
    Check(first.size() == 1 && first[0].find("are 1600x1600, 1600x1600.") != std::string::npos,
          "view sizes: the first are logged (" + (first.empty() ? std::string("none") : first[0]) + ")");
    const auto changed = log.Lines("Frame Generation: the game's view sizes changed to ");
    Check(changed.size() == 19, "view sizes: every change logged for the first lines, then held back (" +
                                    std::to_string(changed.size()) + " lines)");
    Check(changed.size() >= 2 && changed[0].find("changed to 1500x1600, 1600x1600 (1 change in 6 frames") !=
                                     std::string::npos &&
              changed[1].find("changed to 1600x1600, 1600x1600 (1 change in 6 frames") != std::string::npos,
          "view sizes: each change says what it changed to (" +
              (changed.empty() ? std::string("none") : changed[0]) + ")");
}

// Star Citizen fills only one eye's depth: six checks in a row that find
// the checked eye's depth uniform while the other eye's varies hand the
// check to the other eye, and the empty eye takes its depth for the session.
void TestDepthEyes() {
    FrameGenDepthEvidence both;
    both.source_varied = 300.0;
    both.other_varied = 310.0;
    FrameGenDepthEvidence left_clear;
    left_clear.other_varied = 280.0;
    FrameGenDepthEvidence all_far; // scenery only: neither eye varies
    {
        FrameGenDepthEyes eyes;
        for (int i = 0; i < 40; ++i) Check(!eyes.Add(0, both), "depth eyes: a game filling both eyes keeps view 0");
        for (int i = 0; i < 40; ++i) Check(!eyes.Add(0, all_far), "depth eyes: uniform scenery in both eyes decides nothing");
        Check(eyes.Source() == 0 && !eyes.Empty(), "depth eyes: nothing changed for a normal game");
    }
    {
        FrameGenDepthEyes eyes;
        for (int i = 0; i < 5; ++i) Check(!eyes.Add(0, left_clear), "depth eyes: five checks are not enough");
        Check(!eyes.Add(0, both), "depth eyes: a varied check starts over");
        for (int i = 0; i < 5; ++i) Check(!eyes.Add(0, left_clear), "depth eyes: still counting again");
        Check(eyes.Add(0, left_clear), "depth eyes: the sixth check in a row decides");
        Check(eyes.Source() == 1 && eyes.Empty() == std::optional<std::size_t>(0),
              "depth eyes: the right eye is checked and the left takes its depth");
        Check(!eyes.Add(0, both) && !eyes.Add(1, left_clear) && eyes.Empty() == std::optional<std::size_t>(0),
              "depth eyes: decided for the session");
    }
    {
        // The mirror case: the checked eye (view 0) has depth, the other's is
        // clear. The check keeps reading view 0 and the validator keeps what
        // it judged; view 1 takes view 0's depth.
        FrameGenDepthEyes eyes;
        FrameGenDepthEvidence right_clear;
        right_clear.source_varied = 280.0;
        for (int i = 0; i < 5; ++i) Check(!eyes.Add(0, right_clear) && !eyes.Empty(), "depth eyes: mirror, counting");
        Check(!eyes.Add(0, right_clear), "depth eyes: an empty other eye needs no fresh judgement");
        Check(eyes.Source() == 0 && eyes.Empty() == std::optional<std::size_t>(1),
              "depth eyes: the left eye is checked and the right takes its depth");
    }
    {
        FrameGenDepthEyes eyes;
        FrameGenDepthEvidence few = left_clear;
        few.other_varied = 4.0; // a speck of near content: not enough to call the other eye real
        for (int i = 0; i < 20; ++i) Check(!eyes.Add(0, few), "depth eyes: too little variation decides nothing");
        Check(!eyes.Empty(), "depth eyes: still undecided");
    }
}

// The depth validator decides only on evidence. Star Citizen Evocati's
// depth is all zero in both eyes (reversed, described so): as described
// nothing moves, swapped everything sits 2 cm away, and a batch whose
// swapped reading lined up by chance (0.69) took it up, then noise in its
// alike scale probes stepped the scale to 1.88. Depth the same all over is
// never taken up (read as far, it decides nothing: MSFS 2024 starting in
// its menus is still being checked), near and far are swapped only against
// a reading as described that moves content too, a reading holds on
// unchanged evidence, and the scale moves only on probes that show a clear
// trend.
void TestDepthValidator() {
    constexpr double kBinocular = 13184.0; // samples both eyes see per check (a Pimax view)
    auto score = [](double samples, double ratio, double fallback = 0.0) {
        FrameGenDepthScore s;
        s.samples = samples;
        s.none = 0.05 * samples;
        s.error = ratio * s.none;
        s.fallback = fallback;
        return s;
    };
    auto batches = [](FrameGenDepthValidator& validator, const FrameGenDepthEvidence& check, int count) {
        for (int i = 0; i < count * static_cast<int>(kFrameGenDepthBatchChecks); ++i) validator.Add(check);
    };
    auto probes = [](FrameGenDepthEvidence& e, std::array<double, kFrameGenDepthScaleProbes> relative, double samples) {
        e.probed = samples;
        for (std::size_t j = 0; j < relative.size(); ++j) e.probes[j] = 0.1 * samples * relative[j];
    };
    // A cockpit (MSFS's): as described the cockpit moves and lines up, the
    // scale probes are centred; swapped everything moves, lined up badly.
    FrameGenDepthEvidence cockpit;
    cockpit.binocular = kBinocular;
    cockpit.decoded = score(10000.0, 0.3, 1500.0);
    cockpit.swapped = score(kBinocular, 0.8, 9000.0);
    cockpit.source_varied = cockpit.other_varied = 1024.0;
    cockpit.cockpit = 11000.0;
    probes(cockpit, {1.5, 1.25, 1.0, 1.25, 1.4}, 8000.0);
    // Star Citizen's clear depth: no cell varies in either eye; swapped, a
    // batch lines up by chance; its probes are alike but for one.
    FrameGenDepthEvidence clear;
    clear.binocular = kBinocular;
    clear.swapped = score(kBinocular, 0.6, 12500.0);
    probes(clear, {1.0, 1.0, 1.0, 1.0, 0.985}, 600.0);
    {
        // Read as far, depth left clear decides nothing: still being checked
        // (the presenter reports it so, as before), every submission, never
        // swapped or scaled.
        FrameGenDepthValidator validator;
        batches(validator, clear, 10);
        Check(validator.Reading() == FrameGenDepthReading::kUnknown && !validator.Swapped() &&
                  validator.Scale() == 1.0f && validator.Generation() == 0 && validator.Decisions() == 0,
              std::string("depth validator: depth left clear decides nothing, never swapped or scaled (") +
                  ToString(validator.Reading()) + ")");
        Check(validator.WantsCheck(25), "depth validator: depth left clear is still checked every submission");
        // MSFS 2024 starting in its menus: the first batch of the cockpit
        // takes its depth up.
        batches(validator, cockpit, 1);
        Check(validator.Reading() == FrameGenDepthReading::kAsSubmitted && validator.Decisions() == 1,
              std::string("depth validator: the cockpit after clear depth takes it up (") +
                  ToString(validator.Reading()) + ")");
        // Depth the same all over that moves content (cleared to a near
        // value) is not usable, and checked now and then.
        FrameGenDepthEvidence clear_near = clear;
        clear_near.decoded = score(kBinocular, 0.8, 12000.0);
        FrameGenDepthValidator cleared_near;
        batches(cleared_near, clear_near, 10);
        Check(cleared_near.Reading() == FrameGenDepthReading::kUnusable && !cleared_near.Swapped() &&
                  cleared_near.Scale() == 1.0f && cleared_near.Decisions() == 1,
              std::string("depth validator: depth the same all over that moves content is not usable (") +
                  ToString(cleared_near.Reading()) + ")");
        Check(!cleared_near.WantsCheck(25) && cleared_near.WantsCheck(40),
              "depth validator: unusable depth is checked now and then");
        // Locked for a test or a replay (FG_REPLAY_DEPTH=locked): the reading
        // holds whatever the evidence says, and a restart keeps it.
        FrameGenDepthValidator locked;
        locked.LockForTest(FrameGenDepthReading::kAsSubmitted, false, 1.0f);
        const std::uint32_t locked_generation = locked.Generation();
        batches(locked, clear_near, 10);
        locked.Restart();
        Check(locked.Usable() && locked.Reading() == FrameGenDepthReading::kAsSubmitted && !locked.Swapped() &&
                  locked.Scale() == 1.0f && locked.Generation() == locked_generation && locked.Batches() == 10,
              std::string("depth validator: a locked reading changed (") + ToString(locked.Reading()) + ")");
        // The same once depth already in use goes clear: what moves content
        // stops being used.
        FrameGenDepthValidator in_use;
        batches(in_use, cockpit, 1);
        batches(in_use, clear_near, 2);
        Check(in_use.Reading() == FrameGenDepthReading::kUnusable && !in_use.Swapped(),
              "depth validator: depth in use that goes clear and moves content is dropped");
    }
    {
        // Depth in use goes clear and reads as far (MSFS 2024's menus): kept,
        // nothing to take up again, never swapped.
        FrameGenDepthValidator validator;
        batches(validator, cockpit, 1);
        Check(validator.Reading() == FrameGenDepthReading::kAsSubmitted && validator.Decisions() == 1,
              "depth validator: a cockpit's depth is taken up as submitted");
        const float scale = validator.Scale();
        batches(validator, clear, 20);
        Check(validator.Reading() == FrameGenDepthReading::kAsSubmitted && !validator.Swapped() &&
                  validator.Scale() == scale && validator.Decisions() == 1,
              std::string("depth validator: clear depth read as far keeps the reading in use (") +
                  ToString(validator.Reading()) + ")");
        batches(validator, cockpit, 1);
        Check(validator.Reading() == FrameGenDepthReading::kAsSubmitted && validator.Decisions() == 1,
              "depth validator: and nothing changes when the cockpit is back");
    }
    {
        // Varied depth whose reading as described moves too little to be
        // judged: the swapped reading wins against nothing.
        FrameGenDepthEvidence scenery = cockpit;
        scenery.decoded = score(40.0, 0.2);
        scenery.swapped = score(kBinocular, 0.5, 6000.0);
        FrameGenDepthValidator validator;
        batches(validator, scenery, 10);
        Check(validator.Reading() == FrameGenDepthReading::kUnknown && !validator.Swapped(),
              std::string("depth validator: swapped against a reading that moves nothing decides nothing (") +
                  ToString(validator.Reading()) + ")");
        batches(validator, cockpit, 1);
        Check(validator.Reading() == FrameGenDepthReading::kAsSubmitted, "depth validator: then the cockpit decides");
    }
    {
        // Reversed depth described as standard, the evidence following the
        // validator's decoding as a check's does: swapped once, then held.
        FrameGenDepthEvidence wrong = cockpit;
        wrong.decoded = score(kBinocular, 0.95, 11000.0);
        wrong.swapped = score(10000.0, 0.3, 1500.0);
        FrameGenDepthValidator validator;
        for (int i = 0; i < 30; ++i) batches(validator, validator.Swapped() ? cockpit : wrong, 1);
        Check(validator.Reading() == FrameGenDepthReading::kReversed && validator.Swapped() &&
                  validator.Decisions() == 1,
              "depth validator: reversed depth is swapped once and held (" + std::to_string(validator.Decisions()) +
                  " decisions)");
        for (int i = 0; i < 30; ++i) batches(validator, validator.Swapped() ? cockpit : wrong, 1);
        Check(validator.Decisions() == 1, "depth validator: no flip-flopping on unchanged evidence");
    }
    {
        // The scale: probes falling toward the far edge step it up; alike
        // probes with one below the rest do not, though noise orders them
        // falling, nor any probes on depth the same all over.
        FrameGenDepthEvidence further = cockpit;
        probes(further, {1.5, 1.27, 1.0, 0.96, 0.8}, 8000.0);
        FrameGenDepthValidator validator;
        batches(validator, further, 1);
        Check(validator.Scale() > 1.1f, "depth validator: probes falling toward the edge step the scale up (" +
                                            std::to_string(validator.Scale()) + ")");
        FrameGenDepthEvidence alike = cockpit;
        probes(alike, {1.0004, 1.0003, 1.0002, 1.0001, 0.985}, 8000.0);
        FrameGenDepthValidator noise;
        batches(noise, alike, 20);
        Check(noise.Reading() == FrameGenDepthReading::kAsSubmitted && noise.Scale() == 1.0f &&
                  noise.ProbeStep() == 0.08f,
              "depth validator: one probe below alike ones moves nothing (" + std::to_string(noise.Scale()) + ")");
        FrameGenDepthEvidence flat = further;
        flat.source_varied = flat.other_varied = 0.0;
        FrameGenDepthValidator held;
        batches(held, cockpit, 1);
        const float scale = held.Scale();
        batches(held, flat, 20);
        Check(held.Scale() == scale, "depth validator: probes on depth the same all over move nothing (" +
                                         std::to_string(held.Scale()) + ")");
    }
    {
        // A 1 m panel over sky, covering 3x5 check cells away from the view
        // centre. Parallel eyes 6.4 cm apart, horizontal tangents [-2, 1]
        // and [-1, 2], at 1024x1024 half resolution: the sample grid gives
        // 10880 binocular samples, 240 moved by 21.85 px, and 15 varied
        // cells per check. The batch's 720 moved samples exceed 652.8, the
        // normal evidence threshold, despite only 45 varied cells.
        FrameGenDepthEvidence sparse = cockpit;
        sparse.binocular = 10880.0;
        sparse.decoded = score(240.0, 0.3);
        // Even a better swapped score cannot swap on sparse evidence.
        sparse.swapped = score(10880.0, 0.1);
        sparse.source_varied = 15.0;
        sparse.other_varied = 20.0;
        sparse.cockpit = 240.0;
        // Enough probe samples and a strong trend, but scale still needs
        // broader variation, independently of decoded adoption.
        probes(sparse, {1.5, 1.27, 1.0, 0.96, 0.8}, 240.0);
        FrameGenDepthValidator fresh;
        batches(fresh, sparse, 20);
        Check(fresh.Reading() == FrameGenDepthReading::kAsSubmitted && !fresh.Swapped() &&
                  fresh.Scale() == 1.0f && fresh.ProbeStep() == 0.08f && fresh.Decisions() == 1,
              "depth validator: sparse valid foreground is adopted as decoded, without swapping or scaling");

        FrameGenDepthValidator after_menu;
        batches(after_menu, clear, 10);
        batches(after_menu, sparse, 1);
        Check(after_menu.Reading() == FrameGenDepthReading::kAsSubmitted && !after_menu.Swapped() &&
                  after_menu.Decisions() == 1,
              "depth validator: sparse foreground after a clear menu takes up its depth");

        FrameGenDepthValidator in_use;
        batches(in_use, cockpit, 1);
        const auto generation = in_use.Generation();
        batches(in_use, sparse, 20);
        Check(in_use.Reading() == FrameGenDepthReading::kAsSubmitted && !in_use.Swapped() &&
                  in_use.Scale() == 1.0f && in_use.Generation() == generation && in_use.Decisions() == 1,
              "depth validator: looking out at sparse foreground keeps depth already in use");

        // Sparse depth still has to pass the normal evidence rules: bad
        // decoded depth is rejected or dropped, never rescued by a swap.
        FrameGenDepthEvidence wrong = sparse;
        wrong.decoded = score(240.0, 0.95);
        wrong.swapped = score(10880.0, 0.3);
        FrameGenDepthValidator rejected;
        batches(rejected, wrong, 10);
        batches(in_use, wrong, 2);
        Check(rejected.Reading() == FrameGenDepthReading::kUnusable && !rejected.Swapped() &&
                  in_use.Reading() == FrameGenDepthReading::kUnusable && !in_use.Swapped(),
              "depth validator: bad sparse depth is rejected or dropped without swapping");

        // The existing swap boundary remains: the same scores can justify
        // a swap once the depth varies in 16 cells per check.
        wrong.source_varied = kFrameGenDepthVariedCells;
        FrameGenDepthValidator broader;
        batches(broader, wrong, 1);
        Check(broader.Reading() == FrameGenDepthReading::kReversed && broader.Swapped(),
              "depth validator: broader variation still permits a well-evidenced swap");
    }
    {
        // SC Evocati's all-zero reversed depth must stay undecided even
        // when some batches' swapped ratio dips just under kAdopt (0.69).
        FrameGenDepthEvidence zero = clear;
        FrameGenDepthValidator validator;
        for (int i = 0; i < 20; ++i) {
            zero.swapped = score(kBinocular, i % 2 == 0 ? 0.69 : 0.845);
            batches(validator, zero, 1);
        }
        Check(validator.Reading() == FrameGenDepthReading::kUnknown && !validator.Swapped() &&
                  validator.Scale() == 1.0f && validator.ProbeStep() == 0.08f && validator.Decisions() == 0,
              "depth validator: clear reversed depth never adopts a chance swapped reading");

        // A genuinely uniform near buffer is not evidence for adoption
        // either, even when its decoded and swapped scores look good.
        zero.decoded = score(kBinocular, 0.3);
        zero.swapped = score(kBinocular, 0.69);
        probes(zero, {1.5, 1.27, 1.0, 0.96, 0.8}, 8000.0);
        FrameGenDepthValidator uniform;
        batches(uniform, zero, 20);
        Check(!uniform.Usable() && !uniform.Swapped() && uniform.Scale() == 1.0f && uniform.ProbeStep() == 0.08f,
              "depth validator: uniform near depth cannot be adopted, swapped or scaled on good scores");
    }
    {
        // The fallback-share guard and uniform/unjudged-swap gates must
        // agree on which batches count toward recovery after a drop.
        FrameGenDepthValidator recovery;
        batches(recovery, cockpit, 1);
        FrameGenDepthEvidence disproved = cockpit;
        disproved.decoded = score(10000.0, 0.3, 6000.0);
        batches(recovery, disproved, 1);
        Check(!recovery.Usable(), "combined depth guard: mostly-disproved depth drops");

        FrameGenDepthEvidence uniform = cockpit;
        uniform.source_varied = uniform.other_varied = 0.0;
        batches(recovery, uniform, 1);
        Check(!recovery.Usable(), "combined depth guard: uniform depth cannot recover a dropped reading");

        FrameGenDepthEvidence unjudged = cockpit;
        unjudged.decoded = score(40.0, 0.2);
        unjudged.swapped = score(kBinocular, 0.3, 1000.0);
        batches(recovery, unjudged, 1);
        Check(!recovery.Usable() && !recovery.Swapped(),
              "combined depth guard: a swap against an unjudged decoding cannot recover depth");

        batches(recovery, cockpit, 1);
        Check(!recovery.Usable(),
              "combined depth guard: ineligible batches did not consume the first recovery pass");
        batches(recovery, cockpit, 1);
        Check(recovery.Usable() && !recovery.Swapped(),
              "combined depth guard: two eligible passing batches recover the decoded reading");
    }
    {
        // Sparse foreground may recover as decoded, but a good swapped
        // score on sparse evidence cannot consume a recovery pass.
        FrameGenDepthEvidence sparse = cockpit;
        sparse.binocular = 10880.0;
        sparse.decoded = score(240.0, 0.3, 24.0);
        sparse.swapped = score(10880.0, 0.1, 1000.0);
        sparse.source_varied = 15.0;
        sparse.other_varied = 20.0;
        FrameGenDepthValidator recovery;
        batches(recovery, sparse, 1);
        Check(recovery.Usable() && !recovery.Swapped(), "sparse guard recovery: adopted as decoded");
        FrameGenDepthEvidence disproved = sparse;
        disproved.decoded = score(240.0, 0.3, 144.0);
        batches(recovery, disproved, 1);
        Check(!recovery.Usable() && !recovery.Swapped(),
              "sparse guard recovery: majority fallback drops depth without a sparse swap");

        FrameGenDepthEvidence swap_only = sparse;
        swap_only.decoded = score(240.0, 0.8, 24.0);
        batches(recovery, swap_only, 1);
        Check(!recovery.Usable() && !recovery.Swapped(),
              "sparse guard recovery: attractive ineligible swap does not bypass recovery");
        batches(recovery, sparse, 1);
        Check(!recovery.Usable(), "sparse guard recovery: one eligible decoded batch still waits");
        batches(recovery, sparse, 1);
        Check(recovery.Usable() && !recovery.Swapped() && recovery.Scale() == 1.0f,
              "sparse guard recovery: two sparse decoded batches recover without swap or scale");
    }
}

// OpenComposite (an OpenVR game on OpenXR): IVRCompositor::WaitGetPoses
// waits and begins a frame every time it is called, and ends one only once
// both eyes are submitted. A game that asks for poses again first begins a
// frame over the open one, all on one thread: the runtime discards that one
// (XR_FRAME_DISCARDED) and its end never comes. Such frames are abandoned,
// not demoted: nothing pauses, the frames that end are generated from as
// usual, and no runtime call is made for the abandoned ones.
void TestOpenCompositeAbandonsFrames() {
    SessionLog log("opencomposite-abandons");
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    StartPresenter(presenter, gpu, FrameGenSynthesisMode::kInterpolate, kFormat, kAppUsage, FrameGenMultiplier::k2,
                   log.logger.get());
    App app(presenter, runtime);
    for (int i = 0; i < 4; ++i) app.Frame();
    Check(presenter.Status().state == FrameGenState::kActive, "abandoned frames: engaged first");
    const std::uint64_t generated = presenter.Status().generated;
    XrFrameBeginInfo begin{XR_TYPE_FRAME_BEGIN_INFO};
    constexpr int kCycles = 24;
    for (int i = 0; i < kCycles; ++i) {
        app.Wait(); // WaitGetPoses: wait and begin
        Check(presenter.BeginFrame(kSession, &begin, app.calls) == XR_SUCCESS, "abandoned frames: first begin");
        const auto asked = std::chrono::steady_clock::now();
        const XrFrameState state = app.Wait(); // WaitGetPoses again, the frame still open
        Check(std::chrono::steady_clock::now() - asked < 150ms, "abandoned frames: the second wait is not held");
        Check(presenter.BeginFrame(kSession, &begin, app.calls) == XR_FRAME_DISCARDED,
              "abandoned frames: the begin over the open frame reports it discarded");
        app.Release(); // Submit for both eyes, then the end
        Check(XR_SUCCEEDED(app.End(state.predictedDisplayTime)), "abandoned frames: end");
    }
    const FrameGenStatus status = presenter.Status();
    Check(status.state == FrameGenState::kActive && status.demoted == 0,
          "abandoned frames: neither demoted nor paused (state " + std::string(ToString(status.state)) + ", demoted " +
              std::to_string(status.demoted) + ")");
    Check(status.abandoned == kCycles && runtime.discarded == kCycles,
          "abandoned frames: each counted once, and discarded by the runtime itself (" +
              std::to_string(status.abandoned) + ", " + std::to_string(runtime.discarded.load()) + ")");
    // The first frame waited over an open one passes through (the open one
    // could still have ended); after that, each frame that ends is generated
    // from, continuous with the real frame before the abandoned one.
    Check(status.generated >= generated + kCycles - 2,
          "abandoned frames: the frames that end are generated from (" + std::to_string(status.generated - generated) +
              " of " + std::to_string(kCycles) + ")");
    Check(!runtime.ordering_violation && !g_release_violation, "abandoned frames: calls stayed ordered");
    presenter.Stop();
    Check(log.Lines("begins frames over frames it has not ended").size() == 1, "abandoned frames: logged once");
    Check(log.Lines("abandoned=" + std::to_string(kCycles) + ",").size() == 1,
          "abandoned frames: the session summary counts them");
}

// A single abandoned frame (WaitGetPoses called twice once, as around a
// hitch) leaves nothing behind: the frames after it, waited, begun and ended
// in order, engage and are generated from. Its record once stayed a wait
// behind, so every later wait found a frame "open", demoted it, and Frame
// Generation paused within a few frames, again after each retry.
void TestSingleAbandonedFrameLeavesNothingBehind() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    StartPresenter(presenter, gpu, FrameGenSynthesisMode::kInterpolate);
    App app(presenter, runtime);
    for (int i = 0; i < 4; ++i) app.Frame();
    XrFrameBeginInfo begin{XR_TYPE_FRAME_BEGIN_INFO};
    app.Wait();
    Check(presenter.BeginFrame(kSession, &begin, app.calls) == XR_SUCCESS, "one abandoned frame: begin");
    const XrFrameState state = app.Wait();
    Check(presenter.BeginFrame(kSession, &begin, app.calls) == XR_FRAME_DISCARDED,
          "one abandoned frame: the begin over it reports it discarded");
    app.Release();
    Check(XR_SUCCEEDED(app.End(state.predictedDisplayTime)), "one abandoned frame: end");
    const std::uint64_t generated = presenter.Status().generated;
    constexpr int kFrames = 12;
    for (int i = 0; i < kFrames; ++i) app.Frame();
    const FrameGenStatus status = presenter.Status();
    Check(status.state == FrameGenState::kActive && status.demoted == 0,
          "one abandoned frame: later frames neither demote nor pause (state " + std::string(ToString(status.state)) +
              ", demoted " + std::to_string(status.demoted) + ")");
    Check(status.abandoned == 1 && status.generated >= generated + kFrames - 2,
          "one abandoned frame: counted once, and the frames after it are generated from (" +
              std::to_string(status.generated - generated) + " of " + std::to_string(kFrames) + ")");
    Check(!runtime.ordering_violation && !g_release_violation, "one abandoned frame: calls stayed ordered");
}

// A game that only asks for poses while it loads, from the start of a
// session (OpenComposite's session for the game's input, made while it
// loads): frames are waited and begun, none ended, before any frame shows
// which thread ends them. Each begin abandons the frame before it, so once
// the game renders again its ends match their own frames, and Frame
// Generation engages as usual.
void TestAbandonedBeforeFirstEnd() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    StartPresenter(presenter, gpu, FrameGenSynthesisMode::kInterpolate);
    App app(presenter, runtime);
    XrFrameBeginInfo begin{XR_TYPE_FRAME_BEGIN_INFO};
    constexpr int kLoading = 8;
    for (int i = 0; i < kLoading; ++i) {
        app.Wait();
        const XrResult begun = presenter.BeginFrame(kSession, &begin, app.calls);
        Check(begun == (i == 0 ? XR_SUCCESS : XR_FRAME_DISCARDED), "loading: each begin over an open frame discards it");
    }
    app.Release();
    const XrFrameState last = app.Wait();
    Check(presenter.BeginFrame(kSession, &begin, app.calls) == XR_FRAME_DISCARDED, "loading: the last begin discards");
    Check(XR_SUCCEEDED(app.End(last.predictedDisplayTime)), "loading: the first end");
    const std::uint64_t generated = presenter.Status().generated;
    constexpr int kFrames = 12;
    for (int i = 0; i < kFrames; ++i) app.Frame();
    const FrameGenStatus status = presenter.Status();
    Check(status.state == FrameGenState::kActive && status.demoted == 0 && status.abandoned == kLoading,
          "loading: engaged afterwards, nothing demoted, every loading frame abandoned (state " +
              std::string(ToString(status.state)) + ", demoted " + std::to_string(status.demoted) + ", abandoned " +
              std::to_string(status.abandoned) + ")");
    Check(status.generated >= generated + kFrames - 4,
          "loading: the frames after it are generated from (" + std::to_string(status.generated - generated) + " of " +
              std::to_string(kFrames) + ")");
    Check(!runtime.ordering_violation && !g_release_violation, "loading: calls stayed ordered");
}

// Frame Generation turned off just as an OpenComposite game abandons a frame
// the presenter thread was to present: the wait that leaves the presenter
// thread drops that frame, and the game's next call says what it was. Begun
// over, it was abandoned: the next frame's end is that frame's own and
// reaches the runtime (not swallowed as a dropped frame's end).
void TestThreadedExitAtAbandonedFrame() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    StartThreaded(presenter, gpu, FrameGenMultiplier::k2);
    App app(presenter, runtime);
    for (int i = 0; i < 60 && !presenter.Status().threaded; ++i) app.Frame();
    Check(presenter.Status().threaded, "exit at abandoned: presents from its own thread first");
    XrFrameBeginInfo begin{XR_TYPE_FRAME_BEGIN_INFO};
    app.Wait();
    Check(presenter.BeginFrame(kSession, &begin, app.calls) == XR_SUCCESS, "exit at abandoned: begin");
    Check(!presenter.Toggle(), "exit at abandoned: turned off");
    const XrFrameState state = app.Wait(); // leaves the presenter thread
    Check(!presenter.Status().threaded, "exit at abandoned: back inline");
    presenter.BeginFrame(kSession, &begin, app.calls);
    app.Release();
    const std::size_t before = runtime.Submissions();
    Check(XR_SUCCEEDED(app.End(state.predictedDisplayTime)), "exit at abandoned: end");
    Check(runtime.Submissions() == before + 1, "exit at abandoned: the next frame's end reaches the runtime");
    for (int i = 0; i < 4; ++i) {
        const std::size_t submitted = runtime.Submissions();
        app.Frame();
        Check(runtime.Submissions() == submitted + 1, "exit at abandoned: later frames pass straight through");
    }
    const FrameGenStatus status = presenter.Status();
    Check(status.abandoned == 1 && status.demoted == 0,
          "exit at abandoned: the frame counted abandoned once (abandoned " + std::to_string(status.abandoned) + ")");
    Check(!runtime.ordering_violation && !g_release_violation, "exit at abandoned: calls stayed ordered");
}

// A game that waits on its main thread and begins and ends on job threads,
// whose main thread once ended a frame itself (Star Citizen does, now and
// then), with the presenter thread presenting: the main thread's next waits
// come while a job thread's frame is begun. That frame is not the main
// thread's to supersede: when the next job thread begins its frame before
// the first one's end reaches Frame Generation, nothing is abandoned, and
// each end is its own frame's.
void TestThreadedWaitThreadEndsOneFrame() {
    SessionLog log("wait-thread-ends");
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    gpu.threaded = true;
    gpu.jit = g_jit;
    StartPresenter(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, kFormat, kAppUsage, FrameGenMultiplier::k2,
                   log.logger.get());
    App app(presenter, runtime);
    // The main thread's own frames, the last of them ending on it.
    for (int i = 0; i < 60 && !presenter.Status().threaded; ++i) app.Frame();
    Check(presenter.Status().threaded, "wait thread ends: presents from its own thread first");
    XrFrameBeginInfo begin{XR_TYPE_FRAME_BEGIN_INFO};
    auto on_thread = [](const std::function<void()>& call) {
        std::thread worker(call);
        worker.join();
    };
    int discarded = 0;
    for (int i = 0; i < 12; ++i) {
        const XrFrameState first = app.Wait();
        on_thread([&] { discarded += presenter.BeginFrame(kSession, &begin, app.calls) == XR_FRAME_DISCARDED; });
        const XrFrameState second = app.Wait(); // the main thread waits on while the job frame is begun
        on_thread([&] { discarded += presenter.BeginFrame(kSession, &begin, app.calls) == XR_FRAME_DISCARDED; });
        on_thread([&] {
            app.Release();
            Check(XR_SUCCEEDED(app.End(first.predictedDisplayTime)), "wait thread ends: first job end");
        });
        on_thread([&] {
            app.Release();
            Check(XR_SUCCEEDED(app.End(second.predictedDisplayTime)), "wait thread ends: second job end");
        });
        app.Frame(); // and the main thread ends one itself again
    }
    const FrameGenStatus status = presenter.Status();
    Check(status.abandoned == 0 && discarded == 0,
          "wait thread ends: nothing abandoned or discarded (abandoned " + std::to_string(status.abandoned) +
              ", discarded " + std::to_string(discarded) + ")");
    Check(status.threaded && status.state == FrameGenState::kActive, "wait thread ends: still presenting");
    presenter.Stop();
    Check(log.Lines("matched no waited frame").empty() && log.Lines("begins frames over").empty(),
          "wait thread ends: every end found its own frame");
    Check(!runtime.ordering_violation && !g_release_violation, "wait thread ends: calls stayed ordered");
}

// MSFS 2024's order with the presenter thread presenting: its wait thread
// begins frame N + 1 while its render thread's xrEndFrame for frame N is on
// its way in, before that end reaches Frame Generation. Frame N is not
// abandoned: no frame is dropped or reported discarded, and each end is its
// own frame's.
void TestThreadedBeginBeforeOtherThreadsEnd() {
    SessionLog log("begin-before-end");
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    gpu.threaded = true;
    gpu.jit = g_jit;
    StartPresenter(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, kFormat, kAppUsage, FrameGenMultiplier::k2,
                   log.logger.get());
    App app(presenter, runtime);
    // Until the presenter thread runs, a begin reaches the runtime, which
    // discards a frame begun over (as a real runtime would).
    for (int i = 0; i < 60 && !presenter.Status().threaded; ++i) app.Frame();
    Check(presenter.Status().threaded, "begin before end: presents from its own thread first");
    XrFrameBeginInfo begin{XR_TYPE_FRAME_BEGIN_INFO};
    std::mutex mutex;
    std::condition_variable cv;
    std::deque<XrFrameState> begun;
    int begins = 0; // frames the wait thread has begun
    bool done = false;
    std::atomic<int> discarded{0};
    const auto start = std::chrono::steady_clock::now();
    std::thread wait_thread([&] {
        while (std::chrono::steady_clock::now() - start < 1500ms) {
            const XrFrameState state = app.Wait();
            discarded += presenter.BeginFrame(kSession, &begin, app.calls) == XR_FRAME_DISCARDED ? 1 : 0;
            std::scoped_lock lock(mutex);
            begun.push_back(state);
            ++begins;
            cv.notify_all();
        }
        std::scoped_lock lock(mutex);
        done = true;
        cv.notify_all();
    });
    int ended = 0;
    for (;;) {
        XrFrameState state{};
        {
            std::unique_lock lock(mutex);
            cv.wait(lock, [&] { return !begun.empty() || done; });
            if (begun.empty()) break;
            state = begun.front();
            begun.pop_front();
            // The end of frame N comes in only after frame N + 1 has begun
            // (or the run is over).
            cv.wait_for(lock, 200ms, [&] { return begins > ended + 1 || done; });
        }
        SleepPrecise(std::chrono::steady_clock::now() + 4ms);
        app.Release();
        Check(XR_SUCCEEDED(app.End(state.predictedDisplayTime)), "begin before end: end on the render thread");
        ++ended;
    }
    wait_thread.join();
    const FrameGenStatus status = presenter.Status();
    Check(status.threaded && status.state == FrameGenState::kActive,
          "begin before end: presents from its own thread (state " + std::string(ToString(status.state)) + ")");
    Check(status.abandoned == 0 && discarded == 0 && status.demoted == 0,
          "begin before end: nothing abandoned, discarded or demoted (abandoned " + std::to_string(status.abandoned) +
              ", discarded " + std::to_string(discarded.load()) + ", demoted " + std::to_string(status.demoted) + ")");
    Check(status.generated > static_cast<std::uint64_t>(ended) / 2,
          "begin before end: the real frames are generated from (" + std::to_string(status.generated) + " for " +
              std::to_string(ended) + " frames)");
    presenter.Stop();
    Check(log.Lines("matched no waited frame").empty() && log.Lines("begins frames over").empty(),
          "begin before end: every end found its own frame");
    Check(!runtime.ordering_violation && !g_release_violation, "begin before end: calls stayed ordered");
}

// As above with the presenter thread presenting (the app's begins never
// reach the runtime): the begin over an abandoned frame drops it and reports
// it discarded as a runtime would, the next end is matched to its own frame,
// and no wait is held for a frame that never ends.
void TestThreadedOpenCompositeAbandonsFrames() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    StartThreaded(presenter, gpu, FrameGenMultiplier::k2);
    App app(presenter, runtime);
    for (int i = 0; i < 3; ++i) app.Frame();
    XrFrameBeginInfo begin{XR_TYPE_FRAME_BEGIN_INFO};
    int cycles = 0;
    int discarded = 0;
    std::chrono::steady_clock::duration longest{};
    const auto start = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() - start < 1500ms) {
        auto asked = std::chrono::steady_clock::now();
        app.Wait();
        longest = std::max(longest, std::chrono::steady_clock::now() - asked);
        Check(presenter.BeginFrame(kSession, &begin, app.calls) == XR_SUCCESS, "threaded abandoned: first begin");
        asked = std::chrono::steady_clock::now();
        const XrFrameState state = app.Wait();
        longest = std::max(longest, std::chrono::steady_clock::now() - asked);
        discarded += presenter.BeginFrame(kSession, &begin, app.calls) == XR_FRAME_DISCARDED ? 1 : 0;
        std::this_thread::sleep_for(4ms);
        app.Release();
        Check(XR_SUCCEEDED(app.End(state.predictedDisplayTime)), "threaded abandoned: end");
        ++cycles;
    }
    const FrameGenStatus status = presenter.Status();
    Check(status.threaded && status.state == FrameGenState::kActive && status.demoted == 0,
          "threaded abandoned: presents from its own thread, nothing demoted or paused");
    Check(status.abandoned == static_cast<std::uint64_t>(cycles) && discarded == cycles,
          "threaded abandoned: every abandoned frame dropped and reported discarded (" +
              std::to_string(status.abandoned) + ", " + std::to_string(discarded) + " of " + std::to_string(cycles) +
              ")");
    Check(longest < 500ms, "threaded abandoned: no wait held for a frame that never ends (longest " +
                               std::to_string(Seconds(longest)) + " s)");
    Check(status.generated > static_cast<std::uint64_t>(cycles) / 2,
          "threaded abandoned: the frames that end are generated from (" + std::to_string(status.generated) + " for " +
              std::to_string(cycles) + " frames)");
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, "threaded abandoned: calls stayed ordered");
}

// Another thread waiting while the ending thread's engaged frame is open
// keeps today's behaviour: the wait is held, the frame demoted after the hold
// and counted, and three in a row pause. Nothing is abandoned: such games end
// the frame after the hold.
void TestCrossThreadOverlapStillDemotes() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    StartPresenter(presenter, gpu, FrameGenSynthesisMode::kInterpolate);
    App app(presenter, runtime);
    for (int i = 0; i < 4; ++i) app.Frame();
    for (int i = 0; i < 3; ++i) {
        const XrFrameState stalled = app.Wait();
        app.Begin();
        XrFrameState next{};
        std::chrono::steady_clock::duration held{};
        std::thread waiter([&] {
            const auto asked = std::chrono::steady_clock::now();
            next = app.Wait();
            held = std::chrono::steady_clock::now() - asked;
        });
        waiter.join();
        Check(held >= 200ms, "cross-thread overlap: the wait is held before the frame is demoted");
        const std::size_t before = runtime.Submissions();
        app.Release();
        Check(XR_SUCCEEDED(app.End(stalled.predictedDisplayTime)), "cross-thread overlap: the demoted frame ends");
        Check(runtime.Submissions() == before + 1, "cross-thread overlap: a demoted frame submits once");
        app.Begin();
        app.Release();
        Check(XR_SUCCEEDED(app.End(next.predictedDisplayTime)), "cross-thread overlap: the next frame ends");
    }
    const FrameGenStatus status = presenter.Status();
    Check(status.state == FrameGenState::kPaused && status.reason == "the application starts frames before the previous one ends",
          "cross-thread overlap: three demotions in a row pause");
    Check(status.demoted == 3 && status.abandoned == 0 && runtime.discarded == 0,
          "cross-thread overlap: demotions counted, nothing abandoned or discarded");
    Check(!runtime.ordering_violation && !g_release_violation, "cross-thread overlap: calls stayed ordered");
}

// Turned off while the game's wait is held for its cadence (fixed 2x holds
// it about half of each frame): the wait returned into the presenter thread,
// was handed one more frame and logged "engaged" right after "disengaged".
// Each press on logs one engagement and nothing else does. Switched from
// Dynamic standing by to fixed 2x, the engagement is logged too (it was not:
// the state read active throughout).
void TestToggleOffLogsNoEngagement() {
    const std::string name = "toggle off logs no engagement";
    SessionLog log("toggle-engaged");
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    std::unique_ptr<App> owned;
    App* app = nullptr;
    StartJit(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::k2, app, runtime, owned,
             log.logger.get());
    std::atomic<bool> stop{false};
    std::thread game([&] {
        while (!stop) {
            const XrFrameState state = app->Wait();
            app->Begin();
            SleepPrecise(std::chrono::steady_clock::now() + 6ms);
            app->Release();
            Check(XR_SUCCEEDED(app->End(state.predictedDisplayTime)), name + ": end");
        }
    });
    const auto threaded = [&] {
        const auto deadline = std::chrono::steady_clock::now() + 3s;
        while (std::chrono::steady_clock::now() < deadline) {
            const FrameGenStatus status = presenter.Status();
            if (status.state == FrameGenState::kActive && status.threaded) return true;
            std::this_thread::sleep_for(5ms);
        }
        return false;
    };
    constexpr int kPresses = 10;
    int ons = 0;
    for (int i = 0; i < kPresses; ++i) {
        Check(threaded(), name + ": engaged before each press");
        ++ons;
        std::this_thread::sleep_for(std::chrono::milliseconds(60 + 3 * i));
        Check(!presenter.Toggle(), name + ": turned off");
        std::this_thread::sleep_for(100ms);
        Check(presenter.Status().state == FrameGenState::kOff, name + ": reads off");
        Check(presenter.Toggle(), name + ": turned on");
    }
    Check(threaded(), name + ": engaged after the last press");
    ++ons;
    // Dynamic standing by for a game at the refresh rate, then fixed 2x.
    FrameGenResolvedSettings settings;
    settings.enabled = true;
    settings.synthesis_mode = FrameGenSynthesisMode::kExtrapolate;
    settings.multiplier = FrameGenMultiplier::kDynamic;
    presenter.Configure(settings);
    const auto deadline = std::chrono::steady_clock::now() + 3s;
    const auto standing_by = [&] {
        const FrameGenStatus status = presenter.Status();
        return status.standby && !status.threaded && status.state == FrameGenState::kActive;
    };
    while (!standing_by() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(5ms);
    }
    std::this_thread::sleep_for(100ms);
    Check(standing_by(), name + ": Dynamic stands by for a game at the refresh rate");
    settings.multiplier = FrameGenMultiplier::k2;
    presenter.Configure(settings);
    Check(threaded(), name + ": fixed 2x engages from standing by");
    ++ons;
    std::this_thread::sleep_for(100ms);
    stop = true;
    game.join();
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, name + ": calls stayed ordered");
    const std::vector<std::string> lines = log.Lines("Frame Generation");
    const auto engaged = static_cast<std::size_t>(std::count_if(lines.begin(), lines.end(), [](const std::string& line) {
        return line.find("Frame Generation engaged") != std::string::npos;
    }));
    if (std::getenv("FG_TEST_VERBOSE")) {
        for (const std::string& line : lines) std::cerr << "  " << line << '\n';
    }
    Check(engaged == static_cast<std::size_t>(ons),
          name + ": one engagement logged for each (" + std::to_string(engaged) + " logged, " + std::to_string(ons) +
              " expected)");
}

// A just-in-time Extrapolate session against a paced runtime, the halving
// window shortened to a second; Dynamic's benefit guard keeps its own windows
// (it would judge only after these tests' decisions).
void StartHalving(FrameGenPresenter& presenter, GpuLog& gpu, Runtime& runtime, FrameGenMultiplier multiplier, App*& app,
                  std::unique_ptr<App>& owned, Logger* logger) {
    runtime.paced = true;
    StartJit(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, multiplier, app, runtime, owned, logger);
    presenter.SetHalvingWindow(1000ms);
}

// The trace records the game's swapchain acquires and releases only while
// frames are generated or about to be: standing by they are every image of
// every frame, and tell nothing about Frame Generation.
void TestTraceSwapchainCallsOnlyWhileCapturing() {
    SessionLog log("trace-swapchain-calls");
    log.logger->SetLevel(LogLevel::Debug);
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    std::unique_ptr<App> owned;
    App* app = nullptr;
    StartJit(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::kDynamic, app, runtime, owned,
             log.logger.get());
    presenter.SetDynamicPolicy(SteadyDynamic());
    Check(presenter.Trace().Enabled(), "trace: debug logging starts the session's trace");
    RunTicks(*app, 600ms, {1});
    const FrameGenStatus standing_by = presenter.Status();
    Check(standing_by.standby && !presenter.TracesSwapchainCalls(),
          "trace: standing by, the game's acquires and releases are not traced");
    presenter.SetDynamicPolicy(QuickDynamic());
    EngageDynamic(presenter, *app, "trace");
    Check(presenter.TracesSwapchainCalls(), "trace: engaged, the game's acquires and releases are traced");
    presenter.Stop();
    Check(!presenter.TracesSwapchainCalls(), "trace: a stopped session traces nothing");
}

// Submissions the runtime got per second while the game ran `work` for `duration`.
double SubmissionRate(App& app, std::chrono::milliseconds duration, const std::vector<std::chrono::microseconds>& work) {
    const std::size_t first = app.runtime.Submissions();
    const auto start = std::chrono::steady_clock::now();
    RunWork(app, duration, work);
    return static_cast<double>(app.runtime.Submissions() - first) / Seconds(std::chrono::steady_clock::now() - start);
}

std::vector<std::chrono::microseconds> PeriodsOfWork(XrDuration period, double periods) {
    return {std::chrono::microseconds(static_cast<std::int64_t>(static_cast<double>(period) * periods / 1000.0))};
}

double Median(std::vector<double> values) {
    if (values.empty()) return 0.0;
    std::sort(values.begin(), values.end());
    const std::size_t middle = values.size() / 2;
    return values.size() % 2 ? values[middle] : (values[middle - 1] + values[middle]) / 2.0;
}

// The median time between submissions to the runtime from submission
// `first` on, in milliseconds: the cadence they reach it at.
double MedianSubmitInterval(Runtime& runtime, std::size_t first) {
    std::vector<double> intervals;
    std::scoped_lock lock(g_xr_mutex);
    for (std::size_t i = first + 1; i < runtime.submitted_at.size(); ++i) {
        intervals.push_back(
            std::chrono::duration<double, std::milli>(runtime.submitted_at[i] - runtime.submitted_at[i - 1]).count());
    }
    return Median(intervals);
}

// A runtime that holds the frames Frame Generation presents to half its
// refresh rate (Runtime::Throttle), for longer than the halving window: its
// own output is halved too (the runtime makes the frames between), so it is
// logged once, the OSD and the app say so, and Dynamic stands down for it
// and stays standing by through its hold, still saying so. Standing by,
// the game's rate is what the runtime lets it run (half the refresh rate):
// it cannot be told from its own, so Dynamic engages first. Each way a
// runtime may halve the rate: its waits two refreshes apart, from the start;
// automatically, for late frames, Frame Generation's too (a runtime judging
// frames by when their GPU work ends may find them late); and twice its
// period reported, after a while at full rate, where the game's rate is
// judged against the refresh rate, not the halved period. A runtime cutting
// the rate to a third either way is reported the same, the log naming what
// it measured. A fixed multiplier is reported the same way and has nothing
// to stand down to.
void TestRuntimeHalvingStandsDown() {
    struct Case {
        const char* name;
        Runtime::Throttle throttle{Runtime::Throttle::kWaits};
        int refreshes{2}; // Runtime::throttle_refreshes
        bool from_start{false};
        bool automatic{false};
        bool after_full_rate{false};
        FrameGenMultiplier multiplier{FrameGenMultiplier::kDynamic};
        const char* evidence;
        bool one_late{false}; // Runtime::period_one_late (PimaxXR's Smart Smoothing)
    };
    const std::vector<Case> cases{
        {"halving waits", Runtime::Throttle::kWaits, 2, true, false, false, FrameGenMultiplier::kDynamic,
         "to every other refresh at 90 Hz for 1 s (its frame waits blocked)."},
        {"halving late frames", Runtime::Throttle::kWaits, 2, false, true, false, FrameGenMultiplier::kDynamic,
         "to every other refresh at 90 Hz for 1 s (its frame waits blocked)."},
        {"halving the period", Runtime::Throttle::kPeriod, 2, false, false, true, FrameGenMultiplier::kDynamic,
         "to every other refresh at 90 Hz for 1 s (its frame waits blocked; it reported a frame period of 22.2 ms, "
         "twice its refresh period)."},
        {"halving fixed 2x", Runtime::Throttle::kWaits, 2, true, false, false, FrameGenMultiplier::k2,
         "to every other refresh at 90 Hz for 1 s (its frame waits blocked)."},
        {"a third, waits", Runtime::Throttle::kWaits, 3, true, false, false, FrameGenMultiplier::kDynamic,
         "to every third refresh at 90 Hz for 1 s (its frame waits blocked)."},
        {"a third, the period", Runtime::Throttle::kPeriod, 3, false, false, true, FrameGenMultiplier::kDynamic,
         "to every third refresh at 90 Hz for 1 s (its frame waits blocked; it reported a frame period of 33.3 ms, "
         "three times its refresh period)."},
        {"halving the period a wait late", Runtime::Throttle::kPeriod, 2, false, false, true,
         FrameGenMultiplier::kDynamic,
         "to every other refresh at 90 Hz for 1 s (its frame waits blocked; it reported a frame period of 22.2 ms, "
         "twice its refresh period).",
         true},
    };
    const double refresh = 1e9 / static_cast<double>(kPeriod);
    for (const Case& test : cases) {
        const std::string name = test.name;
        FrameGenPresenter presenter;
        GpuLog gpu;
        Runtime runtime;
        runtime.throttle = test.throttle;
        runtime.throttle_refreshes = test.refreshes;
        runtime.throttled = test.from_start;
        runtime.period_one_late = test.one_late;
        // Late at full rate (a frame of 1.35 refreshes), and every frame late
        // for a runtime wanting them two refreshes before they are shown.
        std::vector<std::chrono::microseconds> work = kLightWork;
        if (test.automatic) {
            runtime.throttle_on_after = 5;
            runtime.throttle_off_after = 20;
            runtime.deadline_lead = 2 * kPeriod;
            work = PeriodsOfWork(kPeriod, 1.35);
        }
        SessionLog log(name);
        std::unique_ptr<App> owned;
        App* app = nullptr;
        StartHalving(presenter, gpu, runtime, test.multiplier, app, owned, log.logger.get());
        if (test.after_full_rate) {
            RunWork(*app, 600ms, work);
            Check(presenter.Status().standby, name + ": a game holding the refresh rate stands by");
            runtime.throttled = true;
        }
        const bool dynamic = test.multiplier == FrameGenMultiplier::kDynamic;
        const std::string share = test.refreshes == 2 ? "half" : "a third of";
        if (dynamic) {
            RunWork(*app, 3000ms, work, [&](const XrFrameState&) { return Engaged(presenter); });
            Check(Engaged(presenter), name + ": the game held to " + share + " the refresh rate engages Dynamic");
        } else {
            for (int i = 0; i < 3; ++i) app->Frame();
        }
        // Frame Generation's own output is halved (or cut to a third) too:
        // the runtime makes the frames between.
        const double output = SubmissionRate(*app, 500ms, work);
        const double held = refresh / test.refreshes;
        Check(output < held + 0.1 * refresh && output > held - 0.1 * refresh,
              name + ": the runtime takes Frame Generation's frames at " + share + " the refresh rate (" +
                  std::to_string(output) + " fps)");
        RunWork(*app, 3000ms, work, [&](const XrFrameState&) {
            const FrameGenStatus status = presenter.Status();
            return dynamic ? status.standby : status.runtime_halving;
        });
        FrameGenStatus status = presenter.Status();
        if (dynamic) {
            Check(status.standby && status.runtime_halving && status.dynamic_stand_downs == 1 &&
                      status.dynamic_reason == kHalvingStandDown,
                  name + ": reported, Dynamic stands down (" + status.dynamic_reason + ")");
        } else {
            Check(status.runtime_halving && status.state == FrameGenState::kActive && status.threaded,
                  name + ": reported; a fixed multiplier stays engaged");
        }
        const FrameGenOsdText text = presenter.OsdDescription();
        Check(text.detail == kHalvingDetail && text.reason.size() > std::string(kHalvingReason).size() &&
                  text.reason.substr(text.reason.size() - std::string(kHalvingReason).size()) == kHalvingReason,
              name + ": the OSD and the app say so (" + text.detail + " | " + text.reason + ")");
        // Through the stand-down's hold (a fixed multiplier: engaged), still
        // reported.
        bool cleared = false;
        RunWork(*app, 1000ms, work, [&](const XrFrameState&) {
            cleared = cleared || !presenter.Status().runtime_halving;
            return false;
        });
        status = presenter.Status();
        Check(!cleared && (dynamic ? status.standby && status.dynamic_engagements == 1 : status.threaded),
              name + ": the report stays while the runtime halves the frame rate, and nothing engages again");
        if (test.one_late) {
            // The period reported a wait late, the switch's first held wait
            // read as a refresh's: no two submissions went to one refresh.
            std::scoped_lock lock(g_xr_mutex);
            std::size_t paired = 0;
            for (std::size_t i = 1; i < runtime.submitted_times.size(); ++i) {
                paired += runtime.submitted_times[i] - runtime.submitted_times[i - 1] < kPeriod / 2 ? 1 : 0;
            }
            Check(paired == 0, name + ": no two submissions for one refresh (" + std::to_string(paired) + ")");
        }
        presenter.Stop();
        Check(!runtime.ordering_violation && !g_release_violation, name + ": calls stayed ordered");
        const std::vector<std::string> lines = log.Lines(kHalvingLogged);
        Check(lines.size() == 1 && lines.front().find(test.evidence) != std::string::npos &&
                  lines.front().find("Settings that can do this: SteamVR's Motion Smoothing (Settings > Video), and "
                                     "the game's Motion Smoothing and Throttling Behavior in SteamVR's "
                                     "Per-Application Video Settings; Pimax Play's Smart Smoothing and Lock Frame "
                                     "Rate to Half Refresh Rate (Device settings > Frame rate); Virtual Desktop's "
                                     "SSW; Meta's ASW.") != std::string::npos &&
                  lines.front().find("keep the runtime at full refresh") != std::string::npos &&
                  lines.front().find("probably") == std::string::npos,
              name + ": logged once (" + std::to_string(lines.size()) + " lines" +
                  (lines.empty() ? std::string() : ": " + lines.front()) + ")");
    }
}

// A runtime that halves the frame rate for late frames (Runtime::
// throttle_on_after), with a game late at full rate (a frame of 1.35
// refreshes): standing by, the game is held to half the refresh rate, and
// Dynamic engages, judging it against the refresh rate even where the
// runtime reports the halved period. Frame Generation presents on time, so
// the runtime soon gives every refresh again: nothing is reported, nothing
// stands down, and every refresh gets a frame.
void TestRuntimeHalvingRecovers() {
    for (const Runtime::Throttle throttle : {Runtime::Throttle::kWaits, Runtime::Throttle::kPeriod}) {
        const std::string name =
            std::string("halving recovers, ") + (throttle == Runtime::Throttle::kWaits ? "waits" : "period");
        FrameGenPresenter presenter;
        GpuLog gpu;
        Runtime runtime;
        runtime.throttle = throttle;
        runtime.throttle_on_after = 5;
        runtime.throttle_off_after = 20;
        SessionLog log(throttle == Runtime::Throttle::kWaits ? "recovers-waits" : "recovers-period");
        std::unique_ptr<App> owned;
        App* app = nullptr;
        StartHalving(presenter, gpu, runtime, FrameGenMultiplier::kDynamic, app, owned, log.logger.get());
        const auto work = PeriodsOfWork(kPeriod, 1.35);
        RunWork(*app, 4000ms, work, [&](const XrFrameState&) { return Engaged(presenter); });
        Check(runtime.ThrottleSwitches() >= 1, name + ": standing by, the runtime halved the late game's frame rate");
        Check(Engaged(presenter), name + ": Dynamic engages for the game held to half the refresh rate (" +
                                      presenter.OsdDetailText() + ")");
        RunWork(*app, 1500ms, work);
        const double output = SubmissionRate(*app, 800ms, work);
        const FrameGenStatus status = presenter.Status();
        const double refresh = 1e9 / static_cast<double>(kPeriod);
        Check(!runtime.throttled && Engaged(presenter) && status.dynamic_stand_downs == 0 && !status.runtime_halving,
              name + ": presented on time, the runtime gives every refresh again; nothing reported or stood down (" +
                  status.dynamic_reason + ")");
        Check(output > 0.85 * refresh, name + ": every refresh gets a frame (" + std::to_string(output) + " fps)");
        presenter.Stop();
        Check(!runtime.ordering_violation && !g_release_violation, name + ": calls stayed ordered");
        Check(log.Lines(kHalvingLogged).empty(), name + ": nothing logged");
    }
}

// A runtime already at half rate when Dynamic engages (Frame Generation was
// off while the game ran below the refresh rate: Pimax Play's Smart Smoothing,
// 2026-11-20), and slow to return: full rate only after 120 frames in a row
// on time, about 2.7 s at half rate, longer than the halving window. The game
// (2.6 refreshes a frame) is late at half rate too, so standing by never gets
// it back. Without a push Dynamic stands down a second after engaging and
// the runtime stays at half rate; pushing through for 4 s
// (VECTORXR_FRAMEGEN_HALVING_PUSH), it returns, the report clears, and Dynamic
// stays engaged at every refresh.
void TestRuntimeHalvingPush() {
    for (const bool push : {false, true}) {
        const std::string name = push ? "halving push" : "halving, no push";
        FrameGenPresenter presenter;
        GpuLog gpu;
        Runtime runtime;
        runtime.throttle = Runtime::Throttle::kPeriod;
        SessionLog log(push ? "halving-push" : "halving-no-push");
        std::unique_ptr<App> owned;
        App* app = nullptr;
        StartHalving(presenter, gpu, runtime, FrameGenMultiplier::kDynamic, app, owned, log.logger.get());
        presenter.SetHalvingPush(push ? 4000ms : 0ms);
        // At full rate first, the game holding it: standing by.
        RunWork(*app, 600ms, kLightWork);
        Check(presenter.Status().standby, name + ": a game holding the refresh rate stands by");
        // Turned off; the game slows, and the runtime drops to half rate and
        // stays there for it.
        Check(!presenter.Toggle(), name + ": turned off");
        const auto work = PeriodsOfWork(kPeriod, 2.6);
        {
            std::scoped_lock lock(g_xr_mutex);
            runtime.throttle_on_after = 5;
            runtime.throttle_off_after = 120;
            runtime.throttled = true;
        }
        RunWork(*app, 1500ms, work);
        Check(presenter.Toggle(), name + ": turned on again");
        RunWork(*app, 4000ms, work, [&](const XrFrameState&) { return Engaged(presenter); });
        Check(Engaged(presenter), name + ": Dynamic engages for the game at a third of the refresh rate");
        RunWork(*app, 6000ms, work, [&](const XrFrameState&) {
            return push ? !runtime.throttled && !presenter.Status().runtime_halving : presenter.Status().standby;
        });
        if (!push) {
            RunWork(*app, 1500ms, work);
            const FrameGenStatus status = presenter.Status();
            if (std::getenv("FG_TEST_STATS")) {
                std::cerr << name << ": throttled " << runtime.throttled << ", switches " << runtime.ThrottleSwitches()
                          << ", stand-downs " << status.dynamic_stand_downs << "\n";
            }
            Check(status.standby && status.dynamic_stand_downs >= 1 && runtime.throttled &&
                      status.dynamic_reason == kHalvingStandDown,
                  name + ": Dynamic stands down and the runtime stays at half rate (" + status.dynamic_reason + ")");
            Check(log.Lines("keeps presenting at full rate").empty(), name + ": no push logged");
        } else {
            RunWork(*app, 1500ms, work);
            const double output = SubmissionRate(*app, 800ms, work);
            const FrameGenStatus status = presenter.Status();
            const double refresh = 1e9 / static_cast<double>(kPeriod);
            if (std::getenv("FG_TEST_STATS")) {
                std::cerr << name << ": throttled " << runtime.throttled << ", switches " << runtime.ThrottleSwitches()
                          << ", stand-downs " << status.dynamic_stand_downs << ", output " << output << "\n";
            }
            Check(!runtime.throttled && Engaged(presenter) && status.dynamic_stand_downs == 0 &&
                      !status.runtime_halving,
                  name + ": the runtime returns to full rate and Dynamic stays engaged (" + status.dynamic_reason +
                      ", " + std::to_string(status.dynamic_stand_downs) + " stand-downs)");
            Check(output > 0.85 * refresh, name + ": every refresh gets a frame (" + std::to_string(output) + " fps)");
            Check(log.Lines("keeps presenting at full rate for up to 4 s").size() == 1 &&
                      log.Lines("the runtime returned to full rate").size() == 1,
                  name + ": the push and the return are logged once each");
        }
        presenter.Stop();
        Check(!runtime.ordering_violation && !g_release_violation, name + ": calls stayed ordered");
    }
}

// Nothing is reported against a runtime giving every refresh: engaged at 72,
// 90 and 120 Hz with a game at its own rate below the refresh rate, or at a
// third of it; with a third of the presenter's waits missing a refresh; with
// the presenter thread asking for every wait late, so that it misses every
// other refresh itself; or standing by with a game at a third of the refresh
// rate, whose waits come late (it is slow, the runtime does not hold it), and
// then with one that waits for its next frame while it renders this one, as
// MSFS does, against a runtime whose wait waits for that frame to end: those
// waits are asked for at once and released two refreshes apart, as a
// runtime halving the frame rate releases them, and only the presenter
// thread's waits report that.
void TestRuntimeHalvingNotReported() {
    auto quiet = [](FrameGenPresenter& presenter, Runtime& runtime, SessionLog& log, const std::string& name) {
        const FrameGenStatus status = presenter.Status();
        Check(!status.runtime_halving && status.dynamic_stand_downs == 0 && presenter.OsdDetailText() != kHalvingDetail,
              name + ": nothing reported (" + presenter.OsdDetailText() + ")");
        presenter.Stop();
        Check(!runtime.ordering_violation && !g_release_violation, name + ": calls stayed ordered");
        Check(log.Lines(kHalvingLogged).empty(), name + ": nothing logged");
    };
    for (const int hz : {72, 90, 120}) {
        const std::string name = "not halving " + std::to_string(hz) + " Hz";
        FrameGenPresenter presenter;
        GpuLog gpu;
        Runtime runtime;
        runtime.period = 1'000'000'000 / hz;
        SessionLog log("quiet-" + std::to_string(hz));
        std::unique_ptr<App> owned;
        App* app = nullptr;
        StartHalving(presenter, gpu, runtime, FrameGenMultiplier::kDynamic, app, owned, log.logger.get());
        EngageDynamic(presenter, *app, name);
        RunTicks(*app, 1300ms, {1, 2, 2});
        RunWork(*app, 1300ms, PeriodsOfWork(runtime.period, 3.0));
        Check(Engaged(presenter), name + ": engaged throughout");
        quiet(presenter, runtime, log, name);
    }
    {
        const std::string name = "not halving, missed refreshes";
        FrameGenPresenter presenter;
        GpuLog gpu;
        Runtime runtime;
        runtime.miss_every = 3;
        SessionLog log("quiet-missed");
        std::unique_ptr<App> owned;
        App* app = nullptr;
        StartHalving(presenter, gpu, runtime, FrameGenMultiplier::kDynamic, app, owned, log.logger.get());
        EngageDynamic(presenter, *app, name);
        RunTicks(*app, 2000ms, {1, 2, 2});
        Check(Engaged(presenter), name + ": engaged throughout");
        quiet(presenter, runtime, log, name);
    }
    {
        const std::string name = "not halving, presenter late";
        FrameGenPresenter presenter;
        GpuLog gpu;
        Runtime runtime;
        SessionLog log("quiet-late");
        std::unique_ptr<App> owned;
        App* app = nullptr;
        StartHalving(presenter, gpu, runtime, FrameGenMultiplier::k2, app, owned, log.logger.get());
        for (int i = 0; i < 3; ++i) app->Frame();
        // Each submission takes 1.2 refreshes: the presenter thread asks for
        // its next wait after the next refresh, and the runtime releases it
        // at the one after, two refreshes after the last.
        runtime.submit_sleep_us = static_cast<int>(kPeriod * 6 / 5 / 1000);
        RunWork(*app, 300ms, kLightWork);
        const double output = SubmissionRate(*app, 2000ms, kLightWork);
        const double refresh = 1e9 / static_cast<double>(kPeriod);
        const FrameGenStatus status = presenter.Status();
        Check(output < 0.6 * refresh && status.state == FrameGenState::kActive && status.threaded,
              name + ": engaged, the late presenter thread made only every other refresh (" + std::to_string(output) +
                  " fps)");
        quiet(presenter, runtime, log, name);
    }
    {
        const std::string name = "not halving, slow game standing by";
        FrameGenPresenter presenter;
        GpuLog gpu;
        Runtime runtime;
        SessionLog log("quiet-standby");
        std::unique_ptr<App> owned;
        App* app = nullptr;
        StartHalving(presenter, gpu, runtime, FrameGenMultiplier::kDynamic, app, owned, log.logger.get());
        FrameGenDynamicPolicy policy = QuickDynamic();
        policy.engage_after = 60s; // stands by throughout
        presenter.SetDynamicPolicy(policy);
        RunTicks(*app, 2000ms, {3});
        Check(presenter.Status().standby, name + ": standing by throughout");
        // MSFS-style: the main thread waits for the next frame 2 ms after
        // each wait's release, while the render thread renders this one for
        // 14 ms; the runtime releases that wait a refresh after the frame
        // ends, two refreshes after the last.
        runtime.wait_for_end = true;
        const auto start = std::chrono::steady_clock::now();
        const int frames = RunPipelined(*app, 2000ms, 2ms, 14ms);
        const double rate = frames / Seconds(std::chrono::steady_clock::now() - start);
        const double refresh = 1e9 / static_cast<double>(kPeriod);
        Check(rate < 0.6 * refresh && rate > 0.4 * refresh && presenter.Status().standby,
              name + ": standing by, the pipelined game's waits are released two refreshes apart (" +
                  std::to_string(rate) + " fps)");
        quiet(presenter, runtime, log, name);
    }
}

// Reported and stood down for, standing by: the report stays while the
// game's own waits are halved too, never flapping; once the runtime gives
// every refresh again (its smoothing turned off), the game's waits clear it
// within the window, and a game holding the refresh rate is not engaged
// again. A slower game (frames of 9.5 ms and two refreshes, 60 fps at
// 90 Hz) asks for every wait late, more than three quarters of a refresh
// after the last one's release: its waits held two refreshes apart say
// nothing, but those released at the next refresh clear it too.
void TestRuntimeHalvingClears() {
    for (const bool slow : {false, true}) {
        const std::string name = slow ? "halving clears, slow game" : "halving clears";
        const std::vector<std::chrono::microseconds> work =
            slow ? std::vector<std::chrono::microseconds>{9500us, std::chrono::microseconds(2 * kPeriod / 1000) - 3ms}
                 : kLightWork;
        FrameGenPresenter presenter;
        GpuLog gpu;
        Runtime runtime;
        runtime.throttled = true;
        std::unique_ptr<App> owned;
        App* app = nullptr;
        StartHalving(presenter, gpu, runtime, FrameGenMultiplier::kDynamic, app, owned, nullptr);
        RunWork(*app, 3000ms, work, [&](const XrFrameState&) { return Engaged(presenter); });
        RunWork(*app, 3000ms, work, [&](const XrFrameState&) { return presenter.Status().standby; });
        Check(presenter.Status().standby && presenter.Status().runtime_halving, name + ": reported and stood down");
        bool cleared = false;
        RunWork(*app, 1500ms, work, [&](const XrFrameState&) {
            cleared = cleared || !presenter.Status().runtime_halving;
            return false;
        });
        Check(!cleared, name + ": standing by, the report stays while the runtime halves the frame rate");
        runtime.throttled = false;
        const auto off = std::chrono::steady_clock::now();
        RunWork(*app, 3000ms, work, [&](const XrFrameState&) { return !presenter.Status().runtime_halving; });
        const double took = Seconds(std::chrono::steady_clock::now() - off);
        const FrameGenStatus status = presenter.Status();
        Check(!status.runtime_halving && took < 2.0,
              name + ": the game's waits at the refresh rate clear it (" + std::to_string(took) + " s)");
        if (slow) {
            Check(status.standby && status.dynamic_engagements == 1 && presenter.OsdDetailText() != kHalvingDetail,
                  name + ": standing by through the hold, no longer saying so (" + presenter.OsdDetailText() + ")");
        } else {
            Check(status.standby && status.dynamic_engagements == 1 &&
                      presenter.OsdDetailText().find("The game runs at") == 0,
                  name + ": a game holding the refresh rate stays standing by (" + presenter.OsdDetailText() + ")");
        }
        presenter.Stop();
        Check(!runtime.ordering_violation && !g_release_violation, name + ": calls stayed ordered");
    }
}

// Reported and stood down for, standing by with a game slower than the rate
// the runtime holds it to: each of its waits is asked for late. Released
// just before the held refresh (frames a millisecond short of two
// refreshes), or at once by a runtime that lets a caller later than its held
// refresh go at once (frames of two and a half refreshes,
// Runtime::throttle_late_at_once), such a wait gets a display time on the
// refresh grid: unlike the waits SteamVR with Pimax's headset driver
// releases at once (TestEchoRuntimeClearsHalving), it says nothing about
// halving, and the report stays. Each way a runtime may halve the rate: its
// waits, and its period reported.
void TestRuntimeHalvingStaysForSlowGame() {
    struct Case {
        const char* name;
        Runtime::Throttle throttle{Runtime::Throttle::kWaits};
        bool late_at_once{false};
    };
    const std::vector<Case> cases{
        {"halving stays, waits just in time", Runtime::Throttle::kWaits, false},
        {"halving stays, period just in time", Runtime::Throttle::kPeriod, false},
        {"halving stays, waits at once", Runtime::Throttle::kWaits, true},
        {"halving stays, period at once", Runtime::Throttle::kPeriod, true},
    };
    for (const Case& test : cases) {
        const std::string name = test.name;
        FrameGenPresenter presenter;
        GpuLog gpu;
        Runtime runtime;
        runtime.throttle = test.throttle;
        runtime.throttle_late_at_once = test.late_at_once;
        std::unique_ptr<App> owned;
        App* app = nullptr;
        StartHalving(presenter, gpu, runtime, FrameGenMultiplier::kDynamic, app, owned, nullptr);
        FrameGenDynamicPolicy policy = QuickDynamic();
        policy.hold = policy.hold_max = 60s; // stood down, it stands by throughout
        presenter.SetDynamicPolicy(policy);
        RunWork(*app, 600ms, kLightWork);
        Check(presenter.Status().standby, name + ": a game holding the refresh rate stands by");
        runtime.throttled = true;
        RunWork(*app, 3000ms, kLightWork, [&](const XrFrameState&) { return Engaged(presenter); });
        RunWork(*app, 3000ms, kLightWork, [&](const XrFrameState&) { return presenter.Status().standby; });
        FrameGenStatus status = presenter.Status();
        Check(status.standby && status.runtime_halving && status.dynamic_stand_downs == 1,
              name + ": reported and stood down (" + status.dynamic_reason + ")");
        const std::vector<std::chrono::microseconds> work =
            test.late_at_once ? PeriodsOfWork(kPeriod, 2.5)
                              : std::vector<std::chrono::microseconds>{std::chrono::microseconds(2 * kPeriod / 1000) - 1ms};
        const int quick = runtime.quick_releases;
        bool cleared = false;
        const int frames = RunWork(*app, 2000ms, work, [&](const XrFrameState&) {
            cleared = cleared || !presenter.Status().runtime_halving;
            return false;
        });
        const int released = runtime.quick_releases - quick;
        if (std::getenv("FG_TEST_STATS")) std::cerr << name << ": " << released << " of " << frames << " at once\n";
        Check(frames > 0 && released * 4 >= frames,
              name + ": the slow game's waits came late and were released at once (" + std::to_string(released) +
                  " of " + std::to_string(frames) + ")");
        status = presenter.Status();
        Check(!cleared && status.standby && status.dynamic_stand_downs == 1 &&
                  presenter.OsdDetailText() == kHalvingDetail,
              name + ": the report stays while the runtime halves the frame rate (" + presenter.OsdDetailText() + ")");
        presenter.Stop();
        Check(!runtime.ordering_violation && !g_release_violation, name + ": calls stayed ordered");
    }
}

// Reported and cleared under a fixed multiplier (nothing to stand down to),
// then Dynamic again, engaged as before: a report gone says nothing about
// this engagement, and nothing stands down for it.
void TestRuntimeHalvingClearedDoesNotStandDown() {
    const std::string name = "halving cleared";
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    std::unique_ptr<App> owned;
    App* app = nullptr;
    StartHalving(presenter, gpu, runtime, FrameGenMultiplier::kDynamic, app, owned, nullptr);
    EngageDynamic(presenter, *app, name);
    auto configure = [&](FrameGenMultiplier multiplier) {
        FrameGenResolvedSettings settings;
        settings.enabled = true;
        settings.synthesis_mode = FrameGenSynthesisMode::kExtrapolate;
        settings.multiplier = multiplier;
        presenter.Configure(settings);
    };
    configure(FrameGenMultiplier::k2);
    runtime.throttled = true;
    RunTicks(*app, 3000ms, {1, 2, 2}, [&](const XrFrameState&) { return presenter.Status().runtime_halving; });
    Check(presenter.Status().runtime_halving, name + ": reported at a fixed multiplier");
    runtime.throttled = false;
    RunTicks(*app, 3000ms, {1, 2, 2}, [&](const XrFrameState&) { return !presenter.Status().runtime_halving; });
    Check(!presenter.Status().runtime_halving, name + ": cleared once the runtime gives every refresh");
    configure(FrameGenMultiplier::kDynamic);
    RunTicks(*app, 1500ms, {1, 2, 2});
    const FrameGenStatus status = presenter.Status();
    Check(Engaged(presenter) && status.dynamic_stand_downs == 0 && !status.runtime_halving,
          name + ": Dynamic stays engaged (" + status.dynamic_reason + ")");
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, name + ": calls stayed ordered");
}

// Switched from Dynamic standing by to 2x and back while running: only
// Dynamic stands by, so no summary window's standing-by time goes negative
// and the stretch at 2x is not counted; back in Dynamic the game's rate is
// judged afresh after the settle, not from the frames held at 2x.
void TestDynamicSwitchStandby() {
    const std::string name = "dynamic switch";
    SessionLog log("dynamic-switch");
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    std::unique_ptr<App> owned;
    App* app = nullptr;
    const auto start = std::chrono::steady_clock::now();
    StartJit(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::kDynamic, app, runtime, owned,
             log.logger.get());
    const FrameGenDynamicPolicy policy = SteadyDynamic();
    presenter.SetDynamicPolicy(policy);
    presenter.SetSummaryInterval(300ms);
    auto configure = [&](FrameGenMultiplier multiplier) {
        FrameGenResolvedSettings settings;
        settings.enabled = true;
        settings.synthesis_mode = FrameGenSynthesisMode::kExtrapolate;
        settings.multiplier = multiplier;
        presenter.Configure(settings);
        return std::chrono::steady_clock::now();
    };
    // A game at the refresh rate stands by; then 2x for one at 0.6x of it
    // (held to half), then Dynamic again.
    RunWork(*app, 1000ms, kLightWork);
    const bool stood_by = presenter.Status().standby;
    const auto fixed = configure(FrameGenMultiplier::k2);
    RunTicks(*app, 2500ms, {1, 2, 2});
    const auto switched = configure(FrameGenMultiplier::kDynamic);
    EngageDynamic(presenter, *app, name);
    const auto engaged = std::chrono::steady_clock::now();
    RunTicks(*app, 600ms, {1, 2, 2});
    presenter.Stop();
    Check(stood_by, name + ": standing by for a game at the refresh rate");
    const std::vector<std::string> lines = log.Lines("Frame Generation");
    double standby = 0.0;
    std::string windows;
    std::ptrdiff_t at_2x = -1, standing_by = -1, engages = -1;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        const std::string& line = lines[i];
        const auto index = static_cast<std::ptrdiff_t>(i);
        if (const std::size_t at = line.find("standbyS="); at != std::string::npos) {
            const double window = std::stod(line.substr(at + 9));
            Check(window >= 0.0, name + ": no window's standing-by time is negative (" + line + ")");
            standby += window;
            windows += " " + std::to_string(window);
        }
        if (at_2x < 0 && line.find("multiplier=2x") != std::string::npos) at_2x = index;
        // The last standing-by line before Dynamic engages: the one after the switch.
        if (engages < 0 && line.find("(dynamic) standing by") != std::string::npos) standing_by = index;
        if (engages < 0 && line.find("(dynamic) engages") != std::string::npos) engages = index;
    }
    Check(at_2x >= 0 && standing_by > at_2x && engages > standing_by,
          name + ": back in Dynamic, it stands by before it engages");
    Check(standing_by >= 0 && lines[standing_by].find("frames pass straight through") != std::string::npos,
          name + ": standing by after the switch does not report the rate held at 2x (" +
              (standing_by >= 0 ? lines[standing_by] : std::string()) + ")");
    const double since_switch = Seconds(engaged - switched);
    Check(since_switch >= Seconds(policy.settle + policy.engage_after) - 0.05,
          name + ": it engages only after the settle and a run below the refresh rate (" +
              std::to_string(since_switch) + " s)");
    const double counted = Seconds(fixed - start) + since_switch;
    Check(standby > 1.0 && standby <= counted + 0.4,
          name + ": the stretch at 2x is not standing by (" + std::to_string(standby) + " of " +
              std::to_string(counted) + " s:" + windows + ")");
    Check(!runtime.ordering_violation && !g_release_violation, name + ": calls stayed ordered");
}

// A runtime that keeps halving the frame rate: Dynamic stands down after
// the window, and each time its hold ends it engages again for the game held
// to half the refresh rate. With the report standing, the presenter thread's
// waits show it again within a quarter of the window: each try is brief.
void TestRuntimeHalvingRetriesBriefly() {
    const std::string name = "halving retries";
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.throttled = true;
    std::unique_ptr<App> owned;
    App* app = nullptr;
    StartHalving(presenter, gpu, runtime, FrameGenMultiplier::kDynamic, app, owned, nullptr);
    FrameGenDynamicPolicy policy = QuickDynamic();
    policy.hold = policy.hold_max = 600ms;
    presenter.SetDynamicPolicy(policy);
    // Each engagement: when it began and ended (stood down), in seconds from
    // the start.
    std::vector<std::pair<double, double>> engagements;
    std::uint64_t engaged = 0;
    std::uint64_t stood_down = 0;
    bool reported = false;
    bool cleared = false;
    const auto start = std::chrono::steady_clock::now();
    RunWork(*app, 9000ms, kLightWork, [&](const XrFrameState&) {
        const FrameGenStatus status = presenter.Status();
        const double at = Seconds(std::chrono::steady_clock::now() - start);
        if (status.dynamic_engagements > engaged) {
            engaged = status.dynamic_engagements;
            engagements.push_back({at, -1.0});
        }
        if (status.dynamic_stand_downs > stood_down) {
            stood_down = status.dynamic_stand_downs;
            if (!engagements.empty()) engagements.back().second = at;
        }
        cleared = cleared || (reported && !status.runtime_halving);
        reported = reported || status.runtime_halving;
        return engagements.size() >= 4 && engagements.back().second >= 0.0;
    });
    const FrameGenStatus status = presenter.Status();
    std::string seen;
    for (const auto& [from, to] : engagements) {
        seen += " " + std::to_string(from) + "-" + std::to_string(to);
    }
    Check(engagements.size() >= 4 && engagements.back().second >= 0.0 &&
              status.dynamic_stand_downs == engagements.size() &&
              status.dynamic_reason == kHalvingStandDown && reported && !cleared,
          name + ": stood down for halving after each engagement, reported throughout (" + status.dynamic_reason +
              ";" + seen + ")");
    if (engagements.size() >= 4) {
        Check(engagements[0].second - engagements[0].first >= 0.8,
              name + ": the first engagement is judged over the whole window (" + seen + ")");
        for (std::size_t i = 1; i < engagements.size(); ++i) {
            Check(engagements[i].second >= 0.0 && engagements[i].second - engagements[i].first < 0.7,
                  name + ": engaging again under the report is brief (" + seen + ")");
        }
    }
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, name + ": calls stayed ordered");
}

// Auto against a runtime holding the frames presented to half its refresh
// rate (Pimax Play's Smart Smoothing in issue #95): engaged, every frame
// takes twice its refreshes and reads as late, and Auto stepped up to 4x,
// holding a game the runtime let run at half the refresh rate to an eighth
// of it. Once the presenter thread's waits report the halving, Auto goes
// back to full rate (frames pass straight through, as Dynamic stands down),
// logs why once, and stays there through its hold while the runtime still
// halves; once the runtime gives every refresh again, a game at 60 fps,
// whose shorter frames' waits show that, engages Auto before the hold would
// have ended.
void TestAutoStandsDownForRuntimeHalving() {
    const std::string name = "auto stands down for halving";
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.throttled = true;
    SessionLog log("auto-halving");
    std::unique_ptr<App> owned;
    App* app = nullptr;
    StartHalving(presenter, gpu, runtime, FrameGenMultiplier::kAuto, app, owned, log.logger.get());
    presenter.SetAutoPolicy(200ms, 500ms, 600ms, 300ms);
    FrameGenDynamicPolicy policy = QuickDynamic();
    policy.hold = 6000ms;
    policy.hold_max = 12000ms;
    presenter.SetDynamicPolicy(policy);
    // Held to every other refresh, the game's frames at full rate read as
    // late: Auto engages.
    RunWork(*app, 3000ms, kLightWork, [&](const XrFrameState&) {
        return presenter.Status().multiplier >= 2 && presenter.Status().threaded;
    });
    Check(presenter.Status().multiplier >= 2 && presenter.Status().threaded,
          name + ": the game held to half the refresh rate engages Auto (" +
              std::to_string(presenter.Status().multiplier) + "x)");
    std::uint32_t highest = 0;
    RunWork(*app, 4000ms, kLightWork, [&](const XrFrameState&) {
        const FrameGenStatus status = presenter.Status();
        highest = std::max(highest, status.multiplier);
        return status.runtime_halving && status.full_rate;
    });
    const auto stood_down = std::chrono::steady_clock::now();
    FrameGenStatus status = presenter.Status();
    Check(status.runtime_halving && status.full_rate && status.multiplier == 1 && !status.threaded,
          name + ": reported, Auto goes back to full rate (" + std::to_string(status.multiplier) + "x, highest " +
              std::to_string(highest) + "x)");
    const FrameGenOsdText text = presenter.OsdDescription();
    Check(text.detail == kHalvingDetail, name + ": the OSD and the app say why (" + text.detail + ")");
    // Through the hold, still halved: nothing engages again.
    bool engaged_again = false;
    RunWork(*app, 1500ms, kLightWork, [&](const XrFrameState&) {
        engaged_again = engaged_again || presenter.Status().multiplier > 1;
        return false;
    });
    Check(!engaged_again && presenter.Status().runtime_halving,
          name + ": the runtime still halving, Auto stays at full rate through its hold");
    // Every refresh again: the game's own waits clear the report (a game at
    // 60 fps, as in TestRuntimeHalvingClears: its waits released at the
    // next refresh do), and it engages Auto without waiting out the hold.
    runtime.throttled = false;
    const std::vector<std::chrono::microseconds> slow{9500us,
                                                      std::chrono::microseconds(2 * kPeriod / 1000) - 3ms};
    RunWork(*app, 4000ms, slow, [&](const XrFrameState&) {
        return presenter.Status().multiplier >= 2 && presenter.Status().threaded;
    });
    const double after = Seconds(std::chrono::steady_clock::now() - stood_down);
    status = presenter.Status();
    Check(!status.runtime_halving && status.multiplier >= 2 && status.threaded && after < 5.5,
          name + ": the halving cleared, a slow game engages Auto again before the hold ends (" +
              std::to_string(status.multiplier) + "x after " + std::to_string(after) + " s)");
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, name + ": calls stayed ordered");
    const std::vector<std::string> lines = log.Lines("-> full rate: the runtime holds frames to half rate");
    Check(lines.size() == 1 &&
              lines.front().find("frames pass straight through, retrying in 6 s.") != std::string::npos &&
              lines.front().find("sooner") == std::string::npos,
          name + ": logged once (" + std::to_string(lines.size()) + " lines" +
              (lines.empty() ? std::string() : ": " + lines.front()) + ")");
}

// Auto stood down for runtime halving, then the runtime gives every refresh
// again (its smoothing turned off) with a game slower than the refresh rate
// (frames of 1.35 refreshes), as in issue #95: its waits, asked for late and
// released two refreshes apart either way, cannot show it, so the report
// and Auto's hold stay until the hold runs out. Auto then engages, the
// presenter thread's waits clear the report, and it stays engaged.
void TestAutoHalvingHoldRunsOut() {
    const std::string name = "auto halving hold runs out";
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.throttled = true;
    SessionLog log("auto-halving-hold");
    std::unique_ptr<App> owned;
    App* app = nullptr;
    StartHalving(presenter, gpu, runtime, FrameGenMultiplier::kAuto, app, owned, log.logger.get());
    // No probing down: engaged again, it stays engaged unless it stands down.
    presenter.SetAutoPolicy(200ms, 30s, 600ms, 300ms);
    FrameGenDynamicPolicy policy = QuickDynamic();
    policy.hold = policy.hold_max = 3000ms;
    presenter.SetDynamicPolicy(policy);
    const auto work = PeriodsOfWork(kPeriod, 1.35);
    RunWork(*app, 5000ms, work, [&](const XrFrameState&) {
        const FrameGenStatus status = presenter.Status();
        return status.runtime_halving && status.full_rate;
    });
    const auto stood_down = std::chrono::steady_clock::now();
    FrameGenStatus status = presenter.Status();
    Check(status.runtime_halving && status.full_rate && status.multiplier == 1 && status.halving_retry_s > 0.0,
          name + ": reported, Auto goes back to full rate with retry countdown (" +
              std::to_string(status.multiplier) + "x, retry=" + std::to_string(status.halving_retry_s) + "s)");
    runtime.throttled = false;
    bool engaged = false;
    bool cleared = false;
    RunWork(*app, 1500ms, work, [&](const XrFrameState&) {
        const FrameGenStatus now = presenter.Status();
        engaged = engaged || now.multiplier > 1;
        cleared = cleared || !now.runtime_halving;
        return false;
    });
    Check(!engaged && !cleared,
          name + ": the slow game's waits leave the report, and Auto stays at full rate through its hold");
    RunWork(*app, 4000ms, work, [&](const XrFrameState&) {
        const FrameGenStatus now = presenter.Status();
        return now.multiplier >= 2 && now.threaded && !now.runtime_halving;
    });
    const double after = Seconds(std::chrono::steady_clock::now() - stood_down);
    status = presenter.Status();
    Check(status.multiplier >= 2 && status.threaded && !status.runtime_halving && after > 2.5,
          name + ": once the hold runs out, Auto engages and the presenter thread's waits clear the report (" +
              std::to_string(status.multiplier) + "x after " + std::to_string(after) + " s)");
    bool stood_down_again = false;
    RunWork(*app, 1000ms, work, [&](const XrFrameState&) {
        stood_down_again = stood_down_again || presenter.Status().multiplier < 2;
        return false;
    });
    Check(!stood_down_again && !presenter.Status().runtime_halving, name + ": Auto stays engaged");
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, name + ": calls stayed ordered");
    const std::vector<std::string> lines = log.Lines("-> full rate: the runtime holds frames to half rate");
    Check(lines.size() == 1, name + ": stood down once (" + std::to_string(lines.size()) + " lines)");
}

// Auto against a runtime holding the frames presented to half its refresh
// rate and reporting twice its period (Runtime::Throttle::kPeriod), with a
// game slower than that (frames of 2.7 refreshes): once the halving is
// reported, the game's frames are timed by the period reported and keep it,
// so Auto stays engaged and its generated frames fill every refresh the
// runtime takes, twice what the game alone gets through. Nothing stands down.
void TestAutoKeepsReportedHalving() {
    const std::string name = "auto keeps reported halving";
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.throttle = Runtime::Throttle::kPeriod;
    SessionLog log("auto-reported-halving");
    std::unique_ptr<App> owned;
    App* app = nullptr;
    StartHalving(presenter, gpu, runtime, FrameGenMultiplier::kAuto, app, owned, log.logger.get());
    // No probing down: only what the halving does to Auto is judged.
    presenter.SetAutoPolicy(200ms, 30s, 600ms, 300ms);
    FrameGenDynamicPolicy policy = QuickDynamic();
    policy.hold = policy.hold_max = 6000ms;
    presenter.SetDynamicPolicy(policy);
    // The refresh period is learned at full refresh first.
    RunWork(*app, 600ms, kLightWork);
    runtime.throttled = true;
    const auto work = PeriodsOfWork(kPeriod, 2.7);
    // Only the presenter thread's waits report it: Auto engaged.
    RunWork(*app, 4000ms, work, [&](const XrFrameState&) { return presenter.Status().runtime_halving; });
    FrameGenStatus status = presenter.Status();
    Check(status.runtime_halving, name + ": the slow game engages Auto, and the halving is reported");
    bool full_rate = false;
    RunWork(*app, 1500ms, work, [&](const XrFrameState&) {
        full_rate = full_rate || presenter.Status().multiplier < 2;
        return false;
    });
    const double output = SubmissionRate(*app, 800ms, work);
    status = presenter.Status();
    const double refresh = 1e9 / static_cast<double>(kPeriod);
    Check(!full_rate && status.runtime_halving && status.multiplier >= 2 && status.threaded,
          name + ": Auto stays engaged under the halving it is timed by (" + std::to_string(status.multiplier) + "x)");
    Check(output > 0.4 * refresh,
          name + ": every refresh the runtime takes gets a frame (" + std::to_string(output) + " fps)");
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, name + ": calls stayed ordered");
    Check(log.Lines("-> full rate: the runtime holds frames to half rate").empty(), name + ": nothing stands down");
}

// The same runtime and game, Auto probing down: until the halving is
// reported, every engaged frame reads as late and Auto steps up past 2x.
// Once it is, the game's frames are timed by the period reported, and so is
// whether a probe is within reach: 2x (two reported periods, 44 ms, for the
// game's 30 ms) holds the game, so Auto probes down to it and settles there
// instead of staying a step higher (two generated frames for each real one,
// and the game held to 15 fps), and it never probes full rate, which the
// game cannot hold.
void TestAutoProbesReportedHalving() {
    const std::string name = "auto probes reported halving";
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.throttle = Runtime::Throttle::kPeriod;
    std::unique_ptr<App> owned;
    App* app = nullptr;
    StartHalving(presenter, gpu, runtime, FrameGenMultiplier::kAuto, app, owned, nullptr);
    // Reported after 2 s of halving: Auto has stepped up by then.
    presenter.SetHalvingWindow(2000ms);
    // Steady for a second: eight frames or more at 4x (89 ms a frame).
    presenter.SetAutoPolicy(200ms, 1000ms, 600ms, 300ms);
    FrameGenDynamicPolicy policy = QuickDynamic();
    policy.hold = policy.hold_max = 6000ms;
    presenter.SetDynamicPolicy(policy);
    RunWork(*app, 600ms, kLightWork);
    runtime.throttled = true;
    const auto work = PeriodsOfWork(kPeriod, 2.7);
    std::uint32_t highest = 0;
    RunWork(*app, 5000ms, work, [&](const XrFrameState&) {
        highest = std::max(highest, presenter.Status().multiplier);
        return presenter.Status().runtime_halving;
    });
    Check(presenter.Status().runtime_halving && highest >= 3,
          name + ": the slow game steps Auto up past 2x until the halving is reported (" + std::to_string(highest) +
              "x)");
    // Probes come after a steady second, each confirmed after 0.6 s.
    std::string steps = std::to_string(presenter.Status().multiplier) + "x";
    std::uint32_t last = presenter.Status().multiplier;
    const auto track = [&] {
        const std::uint32_t now = presenter.Status().multiplier;
        if (now != last) steps += " -> " + std::to_string(now) + "x";
        last = now;
        return now;
    };
    RunWork(*app, 8000ms, work, [&](const XrFrameState&) { return track() == 2; });
    std::uint32_t lowest = last, settled_highest = last;
    RunWork(*app, 3000ms, work, [&](const XrFrameState&) {
        const std::uint32_t now = track();
        lowest = std::min(lowest, now);
        settled_highest = std::max(settled_highest, now);
        return false;
    });
    const FrameGenStatus status = presenter.Status();
    Check(lowest == 2 && settled_highest == 2 && status.runtime_halving && status.threaded,
          name + ": Auto probes down to 2x on the period reported and stays there (" + steps + ")");
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, name + ": calls stayed ordered");
}

// The session's first line names the diagnostic view and what it draws, and
// a change during play is logged once: a view left on looks like a fault
// (issue #95's red flashing around the eye-tracked foveation was the
// Confidence view), and the OSD that names it may be off.
void TestDiagnosticViewLogged() {
    const std::string name = "diagnostic view logged";
    FrameGenPresenter presenter;
    GpuLog gpu;
    SessionLog log("diagnostic-view");
    FrameGenResolvedSettings settings;
    settings.enabled = true;
    settings.synthesis_mode = FrameGenSynthesisMode::kExtrapolate;
    settings.diagnostic_view = FrameGenDiagnosticView::kConfidence;
    presenter.Configure(settings);
    presenter.Start(kSession, nullptr, Dispatch(), log.logger.get(), nullptr,
                    [&](const void*, std::string&) { return std::make_unique<FakeGpu>(&gpu); });
    presenter.Configure(settings); // unchanged: nothing more
    settings.diagnostic_view = FrameGenDiagnosticView::kOff;
    presenter.Configure(settings);
    presenter.Stop();
    const std::vector<std::string> lines = log.Lines("Frame Generation");
    const auto count = [&](const std::string& text) {
        return std::count_if(lines.begin(), lines.end(),
                             [&](const std::string& line) { return line.find(text) != std::string::npos; });
    };
    Check(count("Frame Generation enabled for this session") == 1 &&
              count("diagnosticView=confidence (generated frames are drawn red where they fall back to the real "
                    "image); frame pacing") == 1,
          name + ": the session's first line names the view and what it draws");
    Check(count("Frame Generation diagnostic view changed: confidence (generated frames are drawn red where they "
                "fall back to the real image) -> off.") == 1 &&
              count("diagnostic view changed") == 1,
          name + ": a change is logged once");
}

// The first frames Frame Generation makes are logged once, just in time
// (the default) too, with each view as the game submits it: its region of
// the swapchain image and its field of view in degrees (left/right/up/down),
// where a focus view an eye-tracked foveation moves would show.
void TestFirstFramesLogged() {
    const std::string name = "first frames logged";
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    SessionLog log("first-frames");
    std::unique_ptr<App> owned;
    App* app = nullptr;
    StartJit(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::k2, app, runtime, owned,
             log.logger.get());
    RunWork(*app, 3000ms, kLightWork, [&](const XrFrameState&) { return presenter.Status().generated >= 4; });
    Check(presenter.Status().generated >= 4, name + ": generates");
    RunWork(*app, 200ms, kLightWork);
    presenter.Stop();
    const std::vector<std::string> lines = log.Lines("Frame Generation produced its first frames");
    const std::string view = "1600x1600 at 0,0 fov -45.8/45.8/45.8/-45.8";
    Check(lines.size() == 1 &&
              lines.front().find("views=2 (" + view + "; " + view + "), generatedPerFrame=just in time") !=
                  std::string::npos,
          name + ": once, with each view's region and field of view (" +
              (lines.empty() ? std::string("none") : lines.front()) + ")");
}

// A runtime that blocks every wait until its refresh (as Pimax's own,
// Meta's and Varjo's do), with a quick xrEndFrame: one of Frame
// Generation's submissions goes 7 ms late (its xrBeginFrame held up, as a
// write held up on the GPU would hold it), and the submission grid restarts
// from it. The waits after it keep blocking, so the runtime's own cadence is
// known and the grid only guards: within a few refreshes, submissions go at
// their waits' release again, rather than each held past it only a little
// less than the last.
void TestLateSubmissionRecovers() {
    const std::string name = "a late submission recovers";
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    std::unique_ptr<App> owned;
    App* app = nullptr;
    StartHalving(presenter, gpu, runtime, FrameGenMultiplier::k2, app, owned, nullptr);
    for (int i = 0; i < 3; ++i) app->Frame();
    RunWork(*app, 500ms, kLightWork);
    runtime.stall_next_begin_us = 7000;
    RunWork(*app, 400ms, kLightWork);
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, name + ": calls stayed ordered");
    // How long after the refresh that released its wait each of the twelve
    // submissions after the late one went (in milliseconds), beyond the usual
    // (the median of the twelve before it).
    std::vector<double> after;
    {
        std::scoped_lock lock(g_xr_mutex);
        const auto past_refresh = [&](std::size_t i) {
            const auto since = (runtime.submitted_at[i] - runtime.epoch) % std::chrono::nanoseconds(kPeriod);
            return std::chrono::duration<double, std::milli>(since).count();
        };
        const std::int64_t late = runtime.stalled_submission;
        if (late >= 12 && static_cast<std::size_t>(late) + 12 < runtime.submitted_at.size()) {
            const auto index = static_cast<std::size_t>(late);
            std::vector<double> before;
            for (std::size_t i = index - 12; i < index; ++i) before.push_back(past_refresh(i));
            const double usual = Median(before);
            for (std::size_t i = index + 1; i <= index + 12; ++i) after.push_back(past_refresh(i) - usual);
        }
    }
    std::string seen;
    for (const double ms : after) seen += " " + std::to_string(ms).substr(0, 5);
    if (std::getenv("FG_TEST_STATS")) std::cerr << name << ":" << seen << '\n';
    Check(after.size() == 12 && after.front() >= 3.0,
          name + ": the submission after the late one is held past its wait's release (" + seen + ")");
    if (after.size() == 12) {
        Check(Median(std::vector<double>(after.begin() + 3, after.begin() + 9)) <= 1.5,
              name + ": from the fourth refresh after it on, submissions go at their waits' release (" + seen + ")");
    }
}

// --- SteamVR with Pimax's headset driver ------------------------------------------

// Its waits asked for late return at once and report the caller's own
// interval, in whole refreshes, as the period (Runtime::echo), and its
// xrEndFrame takes 2.5 ms. Engaged (Dynamic, and a fixed 2x) for a game at
// 40 fps, Frame Generation's own submissions are back at the refresh rate
// right after a hitch (one of them 20 ms late: an interval of about 25 ms,
// which the runtime reports as two refreshes) and stay there, a refresh
// apart. Spaced by the period reported, they would keep the hitch's
// interval, the runtime echoing it back each time; spaced from when the
// last xrEndFrame returned, that call's 2.5 ms would add to each interval,
// and the runtime would release every wait at once (11.9-13.1 ms apart, not
// 11.1). Nothing is reported as halving, and Dynamic does not stand down.
void TestEchoRuntimeKeepsRefresh() {
    for (const FrameGenMultiplier multiplier : {FrameGenMultiplier::kDynamic, FrameGenMultiplier::k2}) {
        const bool dynamic = multiplier == FrameGenMultiplier::kDynamic;
        const std::string name = std::string("echo runtime, ") + (dynamic ? "dynamic" : "fixed 2x");
        FrameGenPresenter presenter;
        GpuLog gpu;
        Runtime runtime;
        runtime.echo = true;
        runtime.submit_sleep_us = 2500;
        SessionLog log(dynamic ? "echo-dynamic" : "echo-2x");
        std::unique_ptr<App> owned;
        App* app = nullptr;
        StartHalving(presenter, gpu, runtime, multiplier, app, owned, log.logger.get());
        const auto work = PeriodsOfWork(kPeriod, 2.0); // with its end, 25 ms a frame: 40 fps
        if (dynamic) {
            RunWork(*app, 3000ms, work, [&](const XrFrameState&) { return Engaged(presenter); });
            Check(Engaged(presenter), name + ": a game at 40 fps engages Dynamic");
        } else {
            for (int i = 0; i < 3; ++i) app->Frame();
        }
        RunWork(*app, 500ms, work);
        runtime.stall_next_submit_us = 20000;
        RunWork(*app, 300ms, work);
        const double refresh = 1e9 / static_cast<double>(kPeriod);
        for (int window = 1; window <= 2; ++window) {
            const std::size_t first = runtime.Submissions();
            const double output = SubmissionRate(*app, 1000ms, work);
            const double interval = MedianSubmitInterval(runtime, first);
            if (std::getenv("FG_TEST_STATS")) {
                std::cerr << name << ": second " << window << ": " << output << " fps, " << interval << " ms apart\n";
            }
            Check(output >= 0.85 * refresh && interval <= 1.03 * static_cast<double>(kPeriod) / 1e6,
                  name + ": after the hitch, Frame Generation's frames reach the runtime at the refresh rate, a "
                         "refresh apart (second " +
                      std::to_string(window) + ": " + std::to_string(output) + " fps, " + std::to_string(interval) +
                      " ms apart)");
        }
        const FrameGenStatus status = presenter.Status();
        Check(!status.runtime_halving && status.dynamic_stand_downs == 0 &&
                  (dynamic ? Engaged(presenter) : status.state == FrameGenState::kActive && status.threaded),
              name + ": nothing reported, engaged throughout (" + presenter.OsdDetailText() + " | " +
                  status.dynamic_reason + ")");
        presenter.Stop();
        Check(!runtime.ordering_violation && !g_release_violation, name + ": calls stayed ordered");
        Check(log.Lines(kHalvingLogged).empty(), name + ": nothing logged");
    }
}

// That runtime, the presenter thread woken late from a wait that blocked
// (Runtime::oversleep_next_release_us), 9 ms and then 24 ms after its
// refresh, as a system-wide hitch would hold it: the phase that wait sets is
// that late. Held to it, each submission would go that late, the next wait
// would come after the next refresh and return at once (no wait blocking to
// set the phase again), and submissions would stay 12-17 ms apart until the
// phase expired, two seconds on. Within a fifth of a second of each, they
// are back at the refresh rate, a refresh apart.
void TestEchoRuntimeLateWake() {
    for (const FrameGenMultiplier multiplier : {FrameGenMultiplier::kDynamic, FrameGenMultiplier::k2}) {
        const bool dynamic = multiplier == FrameGenMultiplier::kDynamic;
        const std::string name = std::string("echo runtime, late wake, ") + (dynamic ? "dynamic" : "fixed 2x");
        FrameGenPresenter presenter;
        GpuLog gpu;
        Runtime runtime;
        runtime.echo = true;
        runtime.submit_sleep_us = 2500;
        std::unique_ptr<App> owned;
        App* app = nullptr;
        StartHalving(presenter, gpu, runtime, multiplier, app, owned, nullptr);
        const auto work = PeriodsOfWork(kPeriod, 2.0);
        if (dynamic) {
            RunWork(*app, 3000ms, work, [&](const XrFrameState&) { return Engaged(presenter); });
            Check(Engaged(presenter), name + ": a game at 40 fps engages Dynamic");
        } else {
            for (int i = 0; i < 3; ++i) app->Frame();
        }
        RunWork(*app, 500ms, work);
        const double refresh = 1e9 / static_cast<double>(kPeriod);
        for (const int late_ms : {9, 24}) {
            runtime.oversleep_next_release_us = late_ms * 1000;
            RunWork(*app, 1000ms, work, [&](const XrFrameState&) { return runtime.oversleep_next_release_us == 0; });
            Check(runtime.oversleep_next_release_us == 0, name + ": a wait blocked (" + std::to_string(late_ms) + " ms)");
            RunWork(*app, 200ms, work);
            const std::size_t first = runtime.Submissions();
            const double output = SubmissionRate(*app, 1000ms, work);
            const double interval = MedianSubmitInterval(runtime, first);
            if (std::getenv("FG_TEST_STATS")) {
                std::cerr << name << ": " << late_ms << " ms: " << output << " fps, " << interval << " ms apart\n";
            }
            Check(output >= 0.85 * refresh && interval <= 1.03 * static_cast<double>(kPeriod) / 1e6,
                  name + ": woken " + std::to_string(late_ms) +
                      " ms late, Frame Generation's frames are back at the refresh rate, a refresh apart (" +
                      std::to_string(output) + " fps, " + std::to_string(interval) + " ms apart)");
        }
        const FrameGenStatus status = presenter.Status();
        Check(!status.runtime_halving && status.dynamic_stand_downs == 0 &&
                  (dynamic ? Engaged(presenter) : status.state == FrameGenState::kActive && status.threaded),
              name + ": nothing reported, engaged throughout (" + presenter.OsdDetailText() + " | " +
                  status.dynamic_reason + ")");
        presenter.Stop();
        Check(!runtime.ordering_violation && !g_release_violation, name + ": calls stayed ordered");
    }
}

// That runtime once a throttle that reports its period (Runtime::Throttle::
// kPeriod) has been reported and stood down for: the throttle off, a game at
// 50 fps passing frames through asks for each wait late, and the runtime
// reports two refreshes for each at once, holding nothing. Those waits
// clear the report.
void TestEchoRuntimeClearsHalving() {
    const std::string name = "echo runtime clears halving";
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.echo = true;
    runtime.submit_sleep_us = 2500;
    runtime.throttle = Runtime::Throttle::kPeriod;
    std::unique_ptr<App> owned;
    App* app = nullptr;
    StartHalving(presenter, gpu, runtime, FrameGenMultiplier::kDynamic, app, owned, nullptr);
    FrameGenDynamicPolicy policy = QuickDynamic();
    policy.hold = policy.hold_max = 60s; // stood down, it stands by throughout
    presenter.SetDynamicPolicy(policy);
    RunWork(*app, 600ms, kLightWork);
    Check(presenter.Status().standby, name + ": a game holding the refresh rate stands by");
    runtime.throttled = true;
    RunWork(*app, 3000ms, kLightWork, [&](const XrFrameState&) { return Engaged(presenter); });
    Check(Engaged(presenter), name + ": the game held to half the refresh rate engages Dynamic");
    RunWork(*app, 3000ms, kLightWork, [&](const XrFrameState&) { return presenter.Status().standby; });
    FrameGenStatus status = presenter.Status();
    Check(status.standby && status.runtime_halving && status.dynamic_stand_downs == 1,
          name + ": the throttle reported and stood down for (" + status.dynamic_reason + ")");
    runtime.throttled = false;
    const auto work = PeriodsOfWork(kPeriod, 1.55); // 17 ms of work: about 50 fps
    const auto off = std::chrono::steady_clock::now();
    RunWork(*app, 3000ms, work, [&](const XrFrameState&) { return !presenter.Status().runtime_halving; });
    const double took = Seconds(std::chrono::steady_clock::now() - off);
    status = presenter.Status();
    if (std::getenv("FG_TEST_STATS")) std::cerr << name << ": cleared after " << took << " s\n";
    Check(!status.runtime_halving && took < 2.0 && status.standby && presenter.OsdDetailText() != kHalvingDetail,
          name + ": the slow game's waits clear it (" + std::to_string(took) + " s; " + presenter.OsdDetailText() +
              ")");
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, name + ": calls stayed ordered");
}

// That runtime with Auto at full rate: a game at about 51 fps passes its
// frames through, asks for each wait late, and is told its own interval as
// the period, two refreshes, the runtime holding nothing. Judged against
// that period its frames would never read as late and Auto would stay at
// full rate; judged against the refresh period, Auto steps up for it.
// Nothing is reported as halving.
void TestAutoStepsUpOnEchoRuntime() {
    const std::string name = "auto steps up on an echo runtime";
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.echo = true;
    std::unique_ptr<App> owned;
    App* app = nullptr;
    StartHalving(presenter, gpu, runtime, FrameGenMultiplier::kAuto, app, owned, nullptr);
    // No probing down: only the step up is judged.
    presenter.SetAutoPolicy(200ms, 30s, 600ms, 300ms);
    // The refresh period is learned at full refresh first.
    RunWork(*app, 600ms, kLightWork);
    Check(presenter.Status().multiplier == 1 && !presenter.Status().threaded,
          name + ": a game holding the refresh rate stays at full rate");
    const int echoed = runtime.echoed_multiples;
    const auto work = PeriodsOfWork(kPeriod, 1.75); // 19.4 ms of work: about 51 fps
    RunWork(*app, 3000ms, work, [&](const XrFrameState&) {
        const FrameGenStatus now = presenter.Status();
        return now.multiplier >= 2 && now.threaded;
    });
    const int multiples = runtime.echoed_multiples - echoed;
    const FrameGenStatus status = presenter.Status();
    Check(multiples >= 8, name + ": the runtime reported the game's own interval as the period (" +
                              std::to_string(multiples) + " waits)");
    Check(status.multiplier >= 2 && status.threaded && !status.runtime_halving,
          name + ": the game below the refresh rate steps Auto up (" + std::to_string(status.multiplier) + "x)");
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, name + ": calls stayed ordered");
}

// That runtime with the presenter thread late every refresh (a fixed 2x, each
// xrEndFrame taking 1.6 refreshes, as a GPU-bound presenter's may): each of
// its waits is asked for late and released at once, reported as two
// refreshes, for a display time off the refresh grid. The runtime holds
// nothing back, so nothing is reported as halving.
void TestEchoRuntimeLatePresenter() {
    const std::string name = "echo runtime, presenter late";
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.echo = true;
    SessionLog log("echo-late");
    std::unique_ptr<App> owned;
    App* app = nullptr;
    StartHalving(presenter, gpu, runtime, FrameGenMultiplier::k2, app, owned, log.logger.get());
    for (int i = 0; i < 3; ++i) app->Frame();
    runtime.submit_sleep_us = static_cast<int>(kPeriod * 16 / 10 / 1000);
    RunWork(*app, 300ms, kLightWork);
    const int echoed = runtime.echoed_multiples;
    const std::size_t first = runtime.Submissions();
    RunWork(*app, 2000ms, kLightWork);
    const int multiples = runtime.echoed_multiples - echoed;
    const auto submitted = static_cast<int>(runtime.Submissions() - first);
    if (std::getenv("FG_TEST_STATS")) std::cerr << name << ": " << multiples << " multiples, " << submitted << " submitted\n";
    Check(submitted > 0 && multiples * 4 >= submitted * 3,
          name + ": the presenter thread's waits come late, reported as multiples (" + std::to_string(multiples) +
              " of " + std::to_string(submitted) + ")");
    const FrameGenStatus status = presenter.Status();
    Check(!status.runtime_halving && status.dynamic_stand_downs == 0 && status.state == FrameGenState::kActive &&
              status.threaded && presenter.OsdDetailText() != kHalvingDetail,
          name + ": nothing reported, engaged throughout (" + presenter.OsdDetailText() + ")");
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, name + ": calls stayed ordered");
    Check(log.Lines(kHalvingLogged).empty(), name + ": nothing logged");
}

// A hitch on that runtime: one interval of about 55 ms, reported as five
// refreshes, then a game at about 31 fps, each wait reported as three. The
// refresh period stays 90 Hz's (a hitch's period is not another refresh
// rate), so Dynamic engages for the game, judged against 90 Hz.
void TestEchoHitchKeepsRefresh() {
    const std::string name = "echo hitch keeps the refresh period";
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.echo = true;
    runtime.submit_sleep_us = 2500;
    std::unique_ptr<App> owned;
    App* app = nullptr;
    StartHalving(presenter, gpu, runtime, FrameGenMultiplier::kDynamic, app, owned, nullptr);
    RunWork(*app, 600ms, kLightWork);
    Check(presenter.Status().standby, name + ": a game holding the refresh rate stands by");
    // The hitch's interval (its work and its 2.5-ms end) in the middle of
    // what the runtime reports as five refreshes: from four and a half to
    // its reset.
    const auto five = (std::chrono::nanoseconds(kPeriod * 9 / 2) + Runtime::kEchoResetAfter) / 2;
    const auto hitch = std::chrono::duration_cast<std::chrono::microseconds>(five) - 2500us;
    RunWork(*app, 1000ms, {hitch}, [](const XrFrameState&) { return true; });
    std::vector<XrDuration> periods;
    RunWork(*app, 3000ms, PeriodsOfWork(kPeriod, 2.6), [&](const XrFrameState& state) {
        periods.push_back(state.predictedDisplayPeriod);
        return Engaged(presenter);
    });
    Check(!periods.empty() && periods.front() == 5 * kPeriod &&
              std::count(periods.begin() + 1, periods.end(), 3 * kPeriod) * 4 >=
                  static_cast<std::ptrdiff_t>(periods.size() - 1) * 3,
          name + ": the runtime reported the hitch as five refreshes, then mostly three (" +
              (periods.empty() ? std::string("none") : std::to_string(periods.front())) + " first, " +
              std::to_string(periods.size()) + " waits)");
    const FrameGenStatus status = presenter.Status();
    if (std::getenv("FG_TEST_STATS")) std::cerr << name << ": " << status.dynamic_reason << '\n';
    Check(Engaged(presenter) && status.dynamic_reason.find(" of 90.0)") != std::string::npos,
          name + ": Dynamic engages, the game judged against 90 Hz (" + status.dynamic_reason + ")");
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, name + ": calls stayed ordered");
}

// The refresh period follows a longer period only once the periods reported
// have agreed with it for a while. On that runtime, one wait reported as
// four and a half refreshes (no whole number of them, so not its echo of
// the game's interval), then a game at 40 fps, each wait reported as two:
// the refresh period stays 90 Hz's, and Dynamic engages for the game,
// judged against 90 Hz. On a runtime whose refresh rate drops from 90 to
// 72 Hz, with the game keeping up: the refresh period is 72 Hz's within
// about a second and a half (Dynamic, engaging after a second below 90% of
// the refresh rate, would otherwise engage for the game at 72 fps), and a
// slower game is judged against 72 Hz.
void TestRefreshPeriodChanges() {
    {
        const std::string name = "one longer period";
        FrameGenPresenter presenter;
        GpuLog gpu;
        Runtime runtime;
        runtime.echo = true;
        runtime.submit_sleep_us = 2500;
        std::unique_ptr<App> owned;
        App* app = nullptr;
        StartHalving(presenter, gpu, runtime, FrameGenMultiplier::kDynamic, app, owned, nullptr);
        RunWork(*app, 600ms, kLightWork);
        Check(presenter.Status().standby, name + ": a game holding the refresh rate stands by");
        runtime.next_period = kPeriod * 9 / 2;
        std::vector<XrDuration> periods;
        RunWork(*app, 3000ms, PeriodsOfWork(kPeriod, 2.0), [&](const XrFrameState& state) {
            periods.push_back(state.predictedDisplayPeriod);
            return Engaged(presenter);
        });
        Check(periods.size() >= 2 && periods.front() == kPeriod * 9 / 2 &&
                  std::count(periods.begin() + 1, periods.end(), 2 * kPeriod) * 4 >=
                      static_cast<std::ptrdiff_t>(periods.size() - 1) * 3,
              name + ": the runtime reported 4.5 refreshes once, then mostly two (" + std::to_string(periods.size()) +
                  " waits)");
        const FrameGenStatus status = presenter.Status();
        Check(Engaged(presenter) && status.dynamic_reason.find(" of 90.0)") != std::string::npos,
              name + ": Dynamic engages, the game judged against 90 Hz (" + status.dynamic_reason + ")");
        presenter.Stop();
        Check(!runtime.ordering_violation && !g_release_violation, name + ": calls stayed ordered");
    }
    {
        const std::string name = "refresh rate change";
        constexpr XrDuration k72Hz = 1'000'000'000 / 72;
        FrameGenPresenter presenter;
        GpuLog gpu;
        Runtime runtime;
        std::unique_ptr<App> owned;
        App* app = nullptr;
        StartHalving(presenter, gpu, runtime, FrameGenMultiplier::kDynamic, app, owned, nullptr);
        FrameGenDynamicPolicy policy = QuickDynamic();
        policy.engage_after = 1000ms;
        presenter.SetDynamicPolicy(policy);
        RunWork(*app, 600ms, kLightWork);
        Check(presenter.Status().standby, name + ": a game holding the refresh rate stands by");
        runtime.change_period = k72Hz;
        bool engaged = false;
        RunWork(*app, 2500ms, kLightWork, [&](const XrFrameState&) {
            engaged = engaged || Engaged(presenter);
            return engaged;
        });
        Check(!engaged && presenter.Status().standby,
              name + ": the game at the new refresh rate stands by (" + presenter.Status().dynamic_reason + ")");
        std::vector<std::chrono::microseconds> work;
        for (const int ticks : {1, 2, 2}) {
            work.push_back(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::nanoseconds(ticks * k72Hz)) -
                           3ms);
        }
        RunWork(*app, 4000ms, work, [&](const XrFrameState&) { return Engaged(presenter); });
        const FrameGenStatus status = presenter.Status();
        Check(Engaged(presenter) && status.dynamic_reason.find(" of 72.0)") != std::string::npos,
              name + ": Dynamic engages for a slower game, judged against 72 Hz (" + status.dynamic_reason + ")");
        presenter.Stop();
        Check(!runtime.ordering_violation && !g_release_violation, name + ": calls stayed ordered");
    }
}

// Varjo's runtime after a game paused its frame loop (a mission loading):
// display times far ahead, then barely moving until the refreshes catch up
// (Runtime::clock_jump_after). Dynamic stands by meanwhile (presented from
// such display times, refreshes would never reach the game's frames: nothing
// generated, the oldest frame kept shown, and a stand-down waiting for the
// newest frame's refresh), then engages and generates once they advance.
void TestVarjoClockJumpDynamic() {
    const std::string name = "varjo clock jump, dynamic";
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    runtime.clock_jump_after = 500ms;
    runtime.clock_jump_factor = 2.0;
    SessionLog log("varjo-jump-dynamic");
    std::unique_ptr<App> owned;
    App* app = nullptr;
    StartJit(presenter, gpu, FrameGenSynthesisMode::kInterpolate, FrameGenMultiplier::kDynamic, app, runtime, owned,
             log.logger.get());
    presenter.SetDynamicPolicy(GuardDynamic());
    app->eye_speed = 0.5;
    RunWork(*app, 600ms, kLightWork);
    Check(presenter.Status().standby, name + ": a game holding the refresh rate stands by");
    // The mission loads: no frame for 1.2 s; the runtime's display times run
    // 2.4 s ahead and creep until the refreshes catch up.
    std::this_thread::sleep_for(1200ms);
    const std::uint64_t generated_before = presenter.Status().generated;
    const std::uint64_t engagements_before = presenter.Status().dynamic_engagements;
    bool engaged_while_creeping = false;
    const auto creep_start = std::chrono::steady_clock::now();
    RunPipelined(*app, 1800ms, 16ms, 26ms,
                 [&](int, const XrFrameState&) {
                     engaged_while_creeping = engaged_while_creeping || presenter.Status().threaded;
                 },
                 nullptr, 8ms);
    Check(runtime.crept_waits > 60, name + ": the runtime's display times crept (" +
                                        std::to_string(runtime.crept_waits.load()) + " waits)");
    Check(!engaged_while_creeping && presenter.Status().dynamic_engagements == engagements_before,
          name + ": Dynamic stands by while the runtime's display times do not advance (" +
              presenter.Status().dynamic_reason + ")");
    // The refreshes pass the runtime's last display time about 2.4 s after
    // the game resumed; then they advance again (the game keeps rendering: an
    // idle half second would be another stall).
    for (int crept_before = -1; crept_before != runtime.crept_waits &&
                                std::chrono::steady_clock::now() - creep_start < 8000ms;) {
        crept_before = runtime.crept_waits;
        RunPipelined(*app, 400ms, 16ms, 26ms, {}, nullptr, 8ms);
    }
    const int crept = runtime.crept_waits;
    std::chrono::steady_clock::duration gap{};
    RunPipelined(*app, 3000ms, 16ms, 26ms, {}, &gap, 8ms);
    const FrameGenStatus status = presenter.Status();
    Check(runtime.crept_waits == crept, name + ": the runtime's display times advance again");
    Check(status.dynamic_engagements > engagements_before && status.threaded && !status.standby,
          name + ": Dynamic engages once they do (" + status.dynamic_reason + ")");
    Check(status.generated > generated_before + 40,
          name + ": and generates (" + std::to_string(status.generated - generated_before) + " frames)");
    Check(status.distinct_fps > 1.3 * status.app_fps,
          name + ": refreshes show more distinct frames than the game makes (" + std::to_string(status.distinct_fps) +
              " of " + std::to_string(status.app_fps) + " fps)");
    Check(gap < 200ms, name + ": the game is never held (longest frame " +
                           std::to_string(std::chrono::duration<double, std::milli>(gap).count()) + " ms)");
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, name + ": calls stayed ordered");
    const std::vector<std::string> lines = log.Lines("Frame Generation");
    const auto logged = [&](const std::string& text) {
        return std::any_of(lines.begin(), lines.end(), [&](const std::string& line) { return line.find(text) != std::string::npos; });
    };
    Check(!logged("did not end within"), name + ": no drain timed out");
    Check(logged("display times ran") && logged("advance with the time again"),
          name + ": the log says why Dynamic waited, and when it stopped waiting");
}

// SteamVR's display times after a game's pause lag (a refresh after the
// last, as if no time had passed) and then catch up (Runtime::lag_after_gap):
// the catch-up runs no further ahead than before, so the runtime's clock is
// never taken as displaced, and Dynamic engages as usual.
void TestSteamVrLagIsNotDisplaced() {
    const std::string name = "steamvr lag after pauses";
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    runtime.lag_after_gap = 150ms;
    std::unique_ptr<App> owned;
    App* app = nullptr;
    StartJit(presenter, gpu, FrameGenSynthesisMode::kInterpolate, FrameGenMultiplier::kDynamic, app, runtime, owned);
    // Standing by at full rate, the game pauses for 300-600 ms a few times
    // (a loading hitch): each time the runtime's next display time lags. The
    // pauses lower the game's rate over a second; engaging only after longer
    // below it (as by default) it stays standing by.
    FrameGenDynamicPolicy standing = GuardDynamic();
    standing.engage_after = 2000ms;
    presenter.SetDynamicPolicy(standing);
    app->eye_speed = 0.5;
    int frames = 0;
    RunWork(*app, 3000ms, kLightWork, [&](const XrFrameState&) {
        if (++frames % 40 == 0) std::this_thread::sleep_for(std::chrono::milliseconds(300 + 100 * (frames / 40 % 4)));
        return false;
    });
    Check(runtime.lagged_waits >= 3, name + ": the runtime's display times lagged after the pauses (" +
                                         std::to_string(runtime.lagged_waits.load()) + " times, " +
                                         std::to_string(frames) + " frames, engagements " +
                                         std::to_string(presenter.Status().dynamic_engagements) + ", " +
                                         presenter.Status().dynamic_reason + ")");
    Check(presenter.Status().runtime_clock_displacements == 0 && !presenter.Status().runtime_clock_displaced,
          name + ": its clock is never taken as displaced");
    presenter.SetDynamicPolicy(GuardDynamic());
    RunPipelined(*app, 1500ms, 16ms, 26ms, {}, nullptr, 8ms);
    const FrameGenStatus status = presenter.Status();
    Check(status.threaded && !status.standby && status.runtime_clock_displacements == 0,
          name + ": Dynamic engages for a slower game (" + status.dynamic_reason + ")");
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, name + ": calls stayed ordered");
}

// A session's first runtime wait seen with a display time far behind its
// refresh's (Runtime::lag_next; a hitch while the session starts): the
// clock's ceiling is taken over its first waits, so the waits after it never
// look ahead, and Frame Generation presents as usual.
void TestLowFirstClockSample() {
    const std::string name = "low first clock sample";
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    runtime.lag_next = 800'000'000;
    SessionLog log("low-first-sample");
    std::unique_ptr<App> owned;
    App* app = nullptr;
    StartJit(presenter, gpu, FrameGenSynthesisMode::kInterpolate, FrameGenMultiplier::k2, app, runtime, owned,
             log.logger.get());
    app->eye_speed = 0.5;
    RunPipelined(*app, 2000ms, 16ms, 26ms, {}, nullptr, 8ms);
    const FrameGenStatus status = presenter.Status();
    presenter.Stop();
    std::string said;
    for (const std::string& line : log.Lines("display times")) said += " | " + line;
    // A displacement that holds Frame Generation off for good would leave
    // nothing generated. A brief one recovers within a second; it is printed
    // with the waits that caused it (seen twice in about ten full runs under
    // the policy tests' load, never alone), not failed.
    if (status.runtime_clock_displacements > 0) {
        std::cerr << name << ": note: " << status.runtime_clock_displacements << " displacement(s)" << said << '\n';
    }
    Check(status.runtime_clock_displacements <= 1 && !status.runtime_clock_displaced && status.threaded &&
              status.generated > 20,
          name + ": Frame Generation presents and generates (" + std::to_string(status.runtime_clock_displacements) +
              " displacements, " + std::to_string(status.generated) + " generated" + said + ")");
    Check(!runtime.ordering_violation && !g_release_violation, name + ": calls stayed ordered");
}

// Display times that stop moving while each wait still blocks a refresh
// (SteamVR during a game's load; Runtime::stall_clock): three such waits
// stop the presenter thread, the game is not held, and presenting resumes
// once they move with the time again.
void TestStalledClockWhilePresenting() {
    const std::string name = "stalled clock while presenting";
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    SessionLog log("stalled-clock");
    std::unique_ptr<App> owned;
    App* app = nullptr;
    StartJit(presenter, gpu, FrameGenSynthesisMode::kInterpolate, FrameGenMultiplier::k2, app, runtime, owned,
             log.logger.get());
    app->eye_speed = 0.5;
    RunPipelined(*app, 1000ms, 16ms, 26ms, {}, nullptr, 8ms);
    Check(presenter.Status().threaded, name + ": presents from its own thread");
    runtime.stall_clock = true;
    std::chrono::steady_clock::duration gap{};
    bool stopped = false;
    RunPipelined(*app, 800ms, 16ms, 26ms,
                 [&](int, const XrFrameState&) { stopped = stopped || !presenter.Status().threaded; }, &gap, 8ms);
    Check(stopped && presenter.Status().runtime_clock_displaced,
          name + ": the presenter thread stops while display times stand still");
    Check(gap < 400ms, name + ": the game is never held long (longest frame " +
                           std::to_string(std::chrono::duration<double, std::milli>(gap).count()) + " ms)");
    runtime.stall_clock = false;
    const std::uint64_t generated = presenter.Status().generated;
    RunPipelined(*app, 2000ms, 16ms, 26ms, {}, nullptr, 8ms);
    const FrameGenStatus status = presenter.Status();
    Check(!status.runtime_clock_displaced && status.threaded && status.generated > generated + 20,
          name + ": presenting resumes once they move again (" + std::to_string(status.generated - generated) +
              " frames)");
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, name + ": calls stayed ordered");
    const std::vector<std::string> lines = log.Lines("Frame Generation");
    Check(std::any_of(lines.begin(), lines.end(),
                      [](const std::string& line) { return line.find("stopped advancing with the time") != std::string::npos; }),
          name + ": the log says the display times stopped advancing");
}

// OpenXR Toolkit's Turbo above VectorXR (its layer.cpp xrWaitFrame,
// xrBeginFrame, xrEndFrame): after each xrEndFrame it calls the next layer's
// xrWaitFrame on a pool thread (std::async), the game's own xrWaitFrame
// returns a time it makes up without waiting, its xrBeginFrame does nothing,
// and the next xrEndFrame first waits for that pool wait (1 s at most), then
// calls xrBeginFrame and xrEndFrame back to back. Frame Generation, fixed 2x
// and Dynamic, sees each wait from another thread than the one ending, its
// begin right before its end: it engages and stays engaged, demotes,
// abandons and pauses nothing, holds no pool wait past OpenXR Toolkit's 1 s,
// keeps the runtime's calls ordered, and fills the refreshes.
void TestToolkitTurboAbove() {
    for (const FrameGenMultiplier multiplier : {FrameGenMultiplier::k2, FrameGenMultiplier::kDynamic}) {
        const std::string name =
            std::string("toolkit turbo above, ") + (multiplier == FrameGenMultiplier::k2 ? "2x" : "dynamic");
        FrameGenPresenter presenter;
        GpuLog gpu;
        Runtime runtime;
        runtime.paced = true;
        std::unique_ptr<App> owned;
        App* app = nullptr;
        StartJit(presenter, gpu, FrameGenSynthesisMode::kInterpolate, multiplier, app, runtime, owned);
        app->eye_speed = 0.5;
        std::future<XrFrameState> pending = std::async(std::launch::async, [&] { return app->Wait(); });
        int late_waits = 0;
        const auto run = [&](std::chrono::milliseconds duration) {
            const auto start = std::chrono::steady_clock::now();
            while (std::chrono::steady_clock::now() - start < duration) {
                // The game renders its frame (for OpenXR Toolkit's made-up time).
                SleepPrecise(std::chrono::steady_clock::now() + 18ms);
                app->Release();
                if (pending.wait_for(1s) != std::future_status::ready) {
                    ++late_waits; // OpenXR Toolkit would go on without it
                    pending.wait();
                }
                const XrFrameState state = pending.get();
                app->Begin();
                Check(XR_SUCCEEDED(app->End(state.predictedDisplayTime)), name + ": end");
                pending = std::async(std::launch::async, [&] { return app->Wait(); });
            }
        };
        run(1500ms);
        const FrameGenStatus engaged = presenter.Status();
        Check(engaged.threaded && !engaged.standby, name + ": engages");
        const std::size_t first = runtime.Submissions();
        const auto start = std::chrono::steady_clock::now();
        run(2000ms);
        const double seconds = Seconds(std::chrono::steady_clock::now() - start);
        const double output = static_cast<double>(runtime.Submissions() - first) / seconds;
        const FrameGenStatus status = presenter.Status();
        pending.get();
        app->Begin();
        app->End(0, false);
        presenter.Stop();
        Check(status.threaded && !status.standby && status.demoted == 0 && status.abandoned == 0 && status.pauses == 0,
              name + ": stays engaged, nothing demoted, abandoned or paused (demoted " + std::to_string(status.demoted) +
                  ", abandoned " + std::to_string(status.abandoned) + ", pauses " + std::to_string(status.pauses) + ")");
        Check(late_waits == 0, name + ": no pool wait held past OpenXR Toolkit's second (" + std::to_string(late_waits) + ")");
        const double refresh = 1e9 / static_cast<double>(kPeriod);
        Check(output > 0.9 * refresh, name + ": every refresh gets a frame (" + std::to_string(output) + " fps)");
        Check(!runtime.ordering_violation && !g_release_violation, name + ": calls stayed ordered");
    }
}

// PimaxXR clamps a prediction of PVR's that did not advance to 1 ns after the
// last (pimax-openxr frame.cpp xrWaitFrame), as after a wait that returned
// without pacing. Now and then two waits in a row come back so, each still a
// refresh apart: Frame Generation stays engaged (two waits are no stalled
// clock), never gives two of the game's frames the same refresh (their times
// told at least half a refresh apart), and the runtime's submissions keep
// their order.
void TestClampedDisplayTimes() {
    const std::string name = "clamped display times";
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    std::unique_ptr<App> owned;
    App* app = nullptr;
    StartJit(presenter, gpu, FrameGenSynthesisMode::kInterpolate, FrameGenMultiplier::kDynamic, app, runtime, owned);
    app->eye_speed = 0.5;
    RunPipelined(*app, 1000ms, 16ms, 26ms, {}, nullptr, 8ms);
    Check(presenter.Status().threaded && !presenter.Status().standby, name + ": engages");
    const std::size_t first = runtime.Submissions();
    std::vector<XrTime> told;
    bool left = false;
    RunPipelined(
        *app, 2500ms, 16ms, 26ms,
        [&](int frame, const XrFrameState& state) {
            if (frame % 20 == 10) runtime.clamp_next = 2;
            told.push_back(state.predictedDisplayTime);
            left = left || !presenter.Status().threaded;
        },
        nullptr, 8ms);
    const FrameGenStatus status = presenter.Status();
    Check(runtime.clamped_waits >= 10, name + ": the runtime clamped waits (" +
                                           std::to_string(runtime.clamped_waits.load()) + ")");
    Check(!left && status.threaded && !status.standby && !status.runtime_clock_displaced,
          name + ": stays engaged, the clock not displaced");
    std::size_t close = 0;
    for (std::size_t i = 1; i < told.size(); ++i) close += told[i] - told[i - 1] < kPeriod / 2 ? 1 : 0;
    Check(close == 0, name + ": the game's frames are told times at least half a refresh apart (" +
                          std::to_string(close) + " of " + std::to_string(told.size()) + " closer)");
    const auto log = runtime.Snapshot();
    CheckOrderedTimes(std::vector<Submission>(log.begin() + static_cast<std::ptrdiff_t>(first), log.end()), name);
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, name + ": calls stayed ordered");
}

// Auto, its multiplier chosen for a slow game, while the runtime's clock is
// displaced: frames pass straight through, and the multiplier is held (each
// frame, judged against one refresh, would otherwise step it up to 4x for
// nothing, and the game would be held to a quarter of the refresh rate when
// presenting resumed).
void TestAutoHoldsWhileClockDisplaced() {
    const std::string name = "auto holds while the clock is displaced";
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    std::unique_ptr<App> owned;
    App* app = nullptr;
    StartJit(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::kAuto, app, runtime, owned);
    presenter.SetAutoPolicy(200ms, 500ms, 600ms, 300ms);
    RunWork(*app, 2000ms, PeriodsOfWork(kPeriod, 1.6));
    const std::uint32_t settled = presenter.Status().multiplier;
    Check(settled >= 2 && presenter.Status().threaded, name + ": a slow game engages Auto (" +
                                                           std::to_string(settled) + "x)");
    runtime.jump_next = 2'000'000'000;
    std::uint32_t highest = 0;
    RunWork(*app, 1500ms, PeriodsOfWork(kPeriod, 1.6), [&](const XrFrameState&) {
        if (presenter.Status().runtime_clock_displaced) highest = std::max(highest, presenter.Status().multiplier);
        return false;
    });
    Check(highest > 0 && highest <= settled, name + ": the multiplier is held (" + std::to_string(settled) + "x, then " +
                                                 std::to_string(highest) + "x while displaced)");
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, name + ": calls stayed ordered");
}

// Auto at 3x when the runtime's clock recovers: engaging again is a change
// too, and its first frames carry its cost (velocity7 in Star Citizen on
// Virtual Desktop, 2026-10-14: "62% of frames late" stepped 3x up to 4x in
// the second the clock recovered, and the game ran at 22-24 fps instead of
// 48 with no probe down in reach). Here the game's first half second after
// the recovery works 4 refreshes a frame, late at 3x (3.75 at most): left
// out as any change's first frames are. Lateness that lasts past the
// settle still steps the multiplier up.
void TestAutoSettlesAfterClockRecovery() {
    const std::string name = "auto settles after the clock recovers";
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    SessionLog log("auto-clock-recovery");
    std::unique_ptr<App> owned;
    App* app = nullptr;
    StartJit(presenter, gpu, FrameGenSynthesisMode::kInterpolate, FrameGenMultiplier::kAuto, app, runtime, owned,
             log.logger.get());
    // A 30 s probe backoff: no probe down within the test.
    constexpr auto kSettle = 700ms;
    presenter.SetAutoPolicy(kSettle, 500ms, 600ms, 30s);
    const auto needs_3x = PeriodsOfWork(kPeriod, 2.6);
    const auto late_at_3x = PeriodsOfWork(kPeriod, 4.0);
    // Full rate, then 2x, then 3x (each step settles first). The clock stalls
    // as soon as it is 3x, within that step's settle: judged at 3x a second
    // first, bursts of hitches on a busy machine (frames 40-70 ms apart)
    // stepped it to 4x before the test began, twice in about fifteen runs.
    RunWork(*app, 4000ms, needs_3x, [&](const XrFrameState&) {
        return presenter.Status().multiplier == 3 && presenter.Status().threaded;
    });
    const std::uint32_t settled = presenter.Status().multiplier;
    const bool settled_threaded = presenter.Status().threaded;
    runtime.stall_clock = true;
    RunWork(*app, 2000ms, needs_3x, [&](const XrFrameState&) { return presenter.Status().runtime_clock_displaced; });
    const bool displaced = presenter.Status().runtime_clock_displaced;
    RunWork(*app, 500ms, needs_3x);
    runtime.stall_clock = false;
    RunWork(*app, 3000ms, needs_3x, [&](const XrFrameState&) { return !presenter.Status().runtime_clock_displaced; });
    const auto recovered = std::chrono::steady_clock::now();
    const bool recovered_seen = !presenter.Status().runtime_clock_displaced;
    std::uint32_t highest = 0;
    const auto watch = [&](const XrFrameState&) {
        highest = std::max(highest, presenter.Status().multiplier);
        return false;
    };
    RunWork(*app, 500ms, late_at_3x, watch);
    const auto judged = recovered + kSettle + 300ms;
    const auto now = std::chrono::steady_clock::now();
    if (now < judged) {
        RunWork(*app, std::chrono::duration_cast<std::chrono::milliseconds>(judged - now), needs_3x, watch);
    }
    // The control: lateness that lasts still does.
    RunWork(*app, 2500ms, late_at_3x, [&](const XrFrameState&) { return presenter.Status().multiplier == 4; });
    const std::uint32_t stepped = presenter.Status().multiplier;
    presenter.Stop();
    std::string said;
    for (const std::string& line : log.Lines("Frame Generation")) {
        if (line.find("automatic multiplier") != std::string::npos || line.find("display times") != std::string::npos) {
            said += " | " + line.substr(line.find("Frame Generation"));
        }
    }
    Check(settled == 3 && settled_threaded,
          name + ": a game needing 3x gets it (" + std::to_string(settled) + "x" + said + ")");
    Check(displaced && recovered_seen, name + ": display times that stand still displace the clock, then recover");
    Check(highest == 3, name + ": the frames right after the recovery do not step it up (3x, then " +
                            std::to_string(highest) + "x within the settle and 300 ms" + said + ")");
    Check(stepped == 4, name + ": a game late for longer steps up (" + std::to_string(stepped) + "x" + said + ")");
    Check(!runtime.ordering_violation && !g_release_violation, name + ": calls stayed ordered");
}

// Auto at 4x with the game late there: nothing higher to step to, and no
// probe down while it stays late (velocity7 in Star Citizen on Virtual
// Desktop at 144 Hz, 2026-10-14: at 4x the game ran at 22-24 fps with about
// 16 ms of its own work a frame, where it had held 48 at 3x, until the user
// switched 16 s later). Here the runtime takes 1.6 refreshes for each of the
// presenter thread's frames while at 4x, so the game, whose own frames fit
// 3x, is released every eighth refresh: once late as long as a probe backs
// off, Auto probes 3x and stays there. A game too slow for 3x stays at 4x,
// late or not.
void TestAutoLeavesLateCeiling() {
    const std::string name = "auto leaves a ceiling the game is late at";
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    SessionLog log("auto-late-ceiling");
    std::unique_ptr<App> owned;
    App* app = nullptr;
    StartJit(presenter, gpu, FrameGenSynthesisMode::kInterpolate, FrameGenMultiplier::kAuto, app, runtime, owned,
             log.logger.get());
    constexpr auto kBackoff = 1000ms;
    presenter.SetAutoPolicy(500ms, 500ms, 600ms, kBackoff);
    // 4 refreshes of work a frame are late at 3x (3.75 at most), not at 4x
    // (5); 2.6 fit 3x and not 2x (2 at most, within reach 2.35); 5.6 are
    // late at 4x and out of reach of 3x (3.53).
    const auto needs_4x = PeriodsOfWork(kPeriod, 4.0);
    const auto fits_3x = PeriodsOfWork(kPeriod, 2.6);
    const auto too_slow = PeriodsOfWork(kPeriod, 5.6);
    RunWork(*app, 8000ms, needs_4x, [&](const XrFrameState&) {
        return presenter.Status().multiplier == 4 && presenter.Status().threaded;
    });
    const std::uint32_t climbed = presenter.Status().multiplier;
    const bool climbed_threaded = presenter.Status().threaded;
    // Within 4x's settle: the game gets lighter, and the runtime slow.
    runtime.submit_sleep_us = static_cast<int>(kPeriod * 16 / 10 / 1000);
    const auto slowed = std::chrono::steady_clock::now();
    double left_after = -1.0;
    RunWork(*app, 6000ms, fits_3x, [&](const XrFrameState&) {
        if (presenter.Status().multiplier == 4) return false;
        left_after = Seconds(std::chrono::steady_clock::now() - slowed);
        runtime.submit_sleep_us = 0; // slow at 4x only
        return true;
    });
    runtime.submit_sleep_us = 0;
    const std::uint32_t left = presenter.Status().multiplier;
    std::uint32_t lowest = left, highest = left;
    RunWork(*app, 2000ms, fits_3x, [&](const XrFrameState&) {
        lowest = std::min(lowest, presenter.Status().multiplier);
        highest = std::max(highest, presenter.Status().multiplier);
        return false;
    });
    const std::uint32_t kept = presenter.Status().multiplier;
    // The control: a game too slow for 3x steps up again and stays at 4x,
    // late there past twice the backoff (a probe failing doubles it).
    RunWork(*app, 4000ms, too_slow, [&](const XrFrameState&) { return presenter.Status().multiplier == 4; });
    const std::uint32_t slow_climbed = presenter.Status().multiplier;
    std::uint32_t slow_lowest = slow_climbed;
    RunWork(*app, 3500ms, too_slow, [&](const XrFrameState&) {
        slow_lowest = std::min(slow_lowest, presenter.Status().multiplier);
        return false;
    });
    presenter.Stop();
    std::string said;
    for (const std::string& line : log.Lines("Frame Generation")) {
        if (line.find("automatic multiplier") != std::string::npos) {
            said += " | " + line.substr(line.find("Frame Generation"));
        }
    }
    if (std::getenv("FG_TEST_STATS")) std::cerr << name << ": left 4x after " << left_after << " s" << said << "\n";
    Check(climbed == 4 && climbed_threaded,
          name + ": a game of 4 refreshes a frame gets 4x (" + std::to_string(climbed) + "x" + said + ")");
    Check(left == 3 && left_after > 0.0 && left_after < 4.0,
          name + ": late at 4x though its own frames fit 3x, it probes 3x (" + std::to_string(left) + "x after " +
              std::to_string(left_after) + " s" + said + ")");
    Check(lowest == 3 && highest == 3 && kept == 3,
          name + ": and stays there (" + std::to_string(lowest) + "x-" + std::to_string(highest) + "x" + said + ")");
    Check(slow_climbed == 4 && slow_lowest == 4,
          name + ": a game too slow for 3x stays at 4x (" + std::to_string(slow_climbed) + "x, then " +
              std::to_string(slow_lowest) + "x at the lowest" + said + ")");
    Check(log.Lines("no higher one to step to").size() == 1,
          name + ": the probe from the ceiling says why, once" + said);
    Check(!runtime.ordering_violation && !g_release_violation, name + ": calls stayed ordered");
}

// Displaced runtime clocks are logged one by one for the first few, then
// only in summaries: each logged end ends a logged displacement (past the
// first three, the ends were logged without them).
void TestClockLogPairs() {
    const std::string name = "clock log pairs";
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    SessionLog log("clock-pairs");
    std::unique_ptr<App> owned;
    App* app = nullptr;
    StartJit(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::kDynamic, app, runtime, owned,
             log.logger.get());
    RunWork(*app, 600ms, kLightWork);
    int displacements = 0;
    for (int i = 0; i < 5; ++i) {
        runtime.jump_next = 400'000'000; // display times run 0.4 s ahead, then creep
        RunWork(*app, 3000ms, kLightWork, [&](const XrFrameState&) { return presenter.Status().runtime_clock_displaced; });
        displacements += presenter.Status().runtime_clock_displaced ? 1 : 0;
        RunWork(*app, 4000ms, kLightWork, [&](const XrFrameState&) { return !presenter.Status().runtime_clock_displaced; });
        Check(!presenter.Status().runtime_clock_displaced, name + ": display times advance again");
        RunWork(*app, 200ms, kLightWork); // the ceiling is taken anew
    }
    presenter.Stop();
    Check(displacements == 5, name + ": each jump displaced the clock (" + std::to_string(displacements) + " of 5)");
    const std::vector<std::string> lines = log.Lines("Frame Generation: the runtime's display times");
    const auto count = [&](const char* text) {
        return std::count_if(lines.begin(), lines.end(),
                             [&](const std::string& line) { return line.find(text) != std::string::npos; });
    };
    const auto began = count("nothing engages");
    const auto ended = count("advance with the time again (after");
    Check(began == 3 && ended == began,
          name + ": the first three are logged, each with its end (" + std::to_string(began) + " began, " +
              std::to_string(ended) + " ended)");
    Check(!runtime.ordering_violation && !g_release_violation, name + ": calls stayed ordered");
}

// Auto probes a step down once its frames run steady a while: a game whose
// own frames take longer than that step allows fails every probe, with a
// second or two of late frames each (DCS on Varjo, 2026-10-14: 2x -> full
// rate and back every 35 s, "37% / 87% of frames late", at 17-22 ms a frame
// against 11.1 ms refreshes). Auto probes only a game within reach of the
// step, as Dynamic does; one that gets lighter is probed and steps down.
// Run just in time, then with frames written after each real frame, where
// the game's xrEndFrame also waits for its frame's slot (the cadence's hold,
// like its waits', not its own time) and hands the frame to the runtime
// itself (3 ms here: its own time).
void TestAutoProbesNeedRoom() {
    const std::string name = std::string("auto probes need room") + (g_jit ? "" : ", written after each real frame");
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    std::unique_ptr<App> owned;
    App* app = nullptr;
    if (g_jit) {
        StartJit(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::kAuto, app, runtime, owned);
    } else {
        runtime.submit_sleep_us = 3000;
        StartThreaded(presenter, gpu, FrameGenMultiplier::kAuto);
        owned = std::make_unique<App>(presenter, runtime);
        app = owned.get();
    }
    presenter.SetAutoPolicy(200ms, 500ms, 600ms, 300ms);
    RunWork(*app, 2000ms, PeriodsOfWork(kPeriod, 1.6));
    const std::uint32_t settled = presenter.Status().multiplier;
    Check(settled == 2 && presenter.Status().threaded,
          name + ": a game of 1.6 refreshes a frame engages Auto at 2x (" + std::to_string(settled) + "x)");
    int probes = 0;
    std::uint32_t last = settled;
    const auto count_probes = [&](const XrFrameState&) {
        const std::uint32_t now = presenter.Status().multiplier;
        probes += now < last ? 1 : 0;
        last = now;
        return false;
    };
    // Probes would come every 0.3 s, then 0.6, 1.2 and 2.4 s.
    RunWork(*app, 3000ms, PeriodsOfWork(kPeriod, 1.6), count_probes);
    Check(probes == 0 && presenter.Status().multiplier == 2,
          name + ": a game that cannot run at full rate is not probed there (" + std::to_string(probes) + " probes)");
    RunWork(*app, 3000ms, PeriodsOfWork(kPeriod, 0.4), [&](const XrFrameState&) {
        return presenter.Status().multiplier == 1;
    });
    Check(presenter.Status().multiplier == 1,
          name + ": a game that got lighter is probed at full rate and stays there (" +
              std::to_string(presenter.Status().multiplier) + "x)");
    if (!g_jit) {
        // A pipelined game (MSFS): its render thread's xrEndFrame waits for
        // its frame's slot while its main thread works on the next frame.
        // That wait is not taken off the main thread's time: 14 ms a frame
        // cannot run at full rate.
        RunPipelined(*app, 2000ms, 14ms, 12ms);
        Check(presenter.Status().multiplier == 2,
              name + ": a pipelined game of 14 ms a frame engages Auto at 2x (" +
                  std::to_string(presenter.Status().multiplier) + "x)");
        int pipelined_probes = 0;
        std::uint32_t pipelined_last = presenter.Status().multiplier;
        RunPipelined(*app, 3000ms, 14ms, 12ms, [&](int, const XrFrameState&) {
            const std::uint32_t now = presenter.Status().multiplier;
            pipelined_probes += now < pipelined_last ? 1 : 0;
            pipelined_last = now;
        });
        Check(pipelined_probes == 0,
              name + ": a pipelined game that cannot run at full rate is not probed there (" +
                  std::to_string(pipelined_probes) + " probes)");
    }
    presenter.Stop();
    Check(!runtime.ordering_violation && !g_release_violation, name + ": calls stayed ordered");
}

// A CPU-fast/GPU-slow game only exposes its throughput limit once Auto
// probes full rate and the driver's short render queue fills. The ordinary
// engagement warmup is two seconds; keeping it throughout a probe spends
// those seconds on persistently late frames. Judge the actual probe cadence
// after a short transition instead, preserving normal engagement warmup.
void TestAutoGpuBoundProbeReturnsPromptly() {
    for (const FrameGenSynthesisMode mode : {FrameGenSynthesisMode::kExtrapolate, FrameGenSynthesisMode::kInterpolate}) {
        const std::string name = std::string("auto GPU-bound probe, ") +
                                 (mode == FrameGenSynthesisMode::kExtrapolate ? "extrapolate" : "interpolate");
        FrameGenPresenter presenter;
        GpuLog gpu;
        gpu.game_gpu = 17ms;
        gpu.frames_ahead = 4;
        Runtime runtime;
        runtime.paced = true;
        std::unique_ptr<App> owned;
        App* app = nullptr;
        StartJit(presenter, gpu, mode, FrameGenMultiplier::kAuto, app, runtime, owned);
        presenter.SetAutoPolicy(200ms, 500ms, 15s, 300ms);
        app->before_release = [&] { gpu.GameFrame(); };
        RunWork(*app, 2000ms, PeriodsOfWork(kPeriod, 1.6));
        Check(presenter.Status().multiplier == 2 && presenter.Status().threaded,
              name + ": starts with stable 2x output");
        // Preserve the production two-second settle and fifteen-second
        // confirmation. Only probe scheduling is shortened for the test.
        presenter.SetAutoPolicy(2s, 500ms, 15s, 300ms);
        std::optional<TimePoint> probing;
        double failed_ms = 0.0;
        RunWork(*app, 6000ms, {2ms}, [&](const XrFrameState&) {
            const auto now = std::chrono::steady_clock::now();
            const auto multiplier = presenter.Status().multiplier;
            if (!probing && multiplier == 1) probing = now;
            if (probing && multiplier >= 2) {
                failed_ms = Seconds(now - *probing) * 1000.0;
                return true;
            }
            return false;
        });
        std::cerr << "  " << name << ": failed probe lasted " << failed_ms << " ms" << std::endl;
        Check(probing && failed_ms > 0.0 && failed_ms < 1000.0,
              name + ": actual late cadence ends the failed probe within one second (" +
                  std::to_string(failed_ms) + " ms)");
        // The failed probe's backoff still permits a lighter scene to
        // recover; no capture-latency observation permanently pins a rate.
        {
            std::scoped_lock lock(gpu.timeline_mutex);
            gpu.game_gpu = 3ms;
        }
        RunWork(*app, 4500ms, {2ms});
        Check(presenter.Status().multiplier == 1,
              name + ": a lighter GPU workload returns to full rate");
        presenter.Stop();
        Check(!runtime.ordering_violation && !g_release_violation, name + ": calls stayed ordered");
    }
}

// Constant capture latency can exceed a refresh while captures still finish
// every refresh. It is not proof of a throughput limit. Such a game must
// reach full rate, and a single transition hitch must not fail its probe.
void TestAutoProbeAllowsLatencyAndShortHitch() {
    for (const FrameGenSynthesisMode mode : {FrameGenSynthesisMode::kExtrapolate, FrameGenSynthesisMode::kInterpolate}) {
        const std::string name = std::string("auto latency and transient, ") +
                                 (mode == FrameGenSynthesisMode::kExtrapolate ? "extrapolate" : "interpolate");
        FrameGenPresenter presenter;
        GpuLog gpu;
        gpu.capture_lag = 17ms;
        Runtime runtime;
        runtime.paced = true;
        std::unique_ptr<App> owned;
        App* app = nullptr;
        StartJit(presenter, gpu, mode, FrameGenMultiplier::kAuto, app, runtime, owned);
        presenter.SetAutoPolicy(200ms, 500ms, 15s, 300ms);
        RunWork(*app, 2000ms, PeriodsOfWork(kPeriod, 1.6));
        Check(presenter.Status().multiplier == 2, name + ": starts at 2x");
        presenter.SetAutoPolicy(2s, 500ms, 15s, 300ms);
        RunWork(*app, 5000ms, {2ms}, [&](const XrFrameState&) {
            return presenter.Status().multiplier == 1;
        });
        Check(presenter.Status().multiplier == 1,
              name + ": fixed latency does not prohibit full-rate throughput");
        const auto started = std::chrono::steady_clock::now();
        bool hitched = false;
        bool failed = false;
        RunWork(*app, 2400ms, {2ms}, [&](const XrFrameState&) {
            if (!hitched && std::chrono::steady_clock::now() - started >= 300ms) {
                runtime.stall_next_submit_us = 120'000;
                hitched = true;
            }
            failed = failed || presenter.Status().multiplier != 1;
            return false;
        });
        Check(hitched && !failed && presenter.Status().multiplier == 1,
              name + ": one late frame does not fail an otherwise steady probe");
        presenter.Stop();
        Check(!runtime.ordering_violation && !g_release_violation, name + ": calls stayed ordered");
    }
}

// The "automatic multiplier" lines a session logged, for a failing check.
std::string AutoLines(SessionLog& log) {
    std::string said;
    for (const std::string& line : log.Lines("Frame Generation")) {
        if (line.find("automatic multiplier") != std::string::npos || line.find("Frame Generation engaged") != std::string::npos) {
            said += " | " + line.substr(line.find("Frame Generation"));
        }
    }
    return said;
}

// Turning Frame Generation off and on is how a user asks Auto for a fresh
// look (Star Citizen, 2026-11-21: three presses 14 s after a step to 4x each
// engaged again at 4x, the 80 s back-off still running). Auto starts over as
// at session start: full rate, then the multiplier the game needs now, with
// the first back-off before its first probe.
void TestAutoToggleStartsFresh() {
    const std::string name = "auto toggle";
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    runtime.paced = true;
    SessionLog log("auto-toggle");
    std::unique_ptr<App> owned;
    App* app = nullptr;
    StartJit(presenter, gpu, FrameGenSynthesisMode::kInterpolate, FrameGenMultiplier::kAuto, app, runtime, owned,
             log.logger.get());
    presenter.SetAutoPolicy(300ms, 500ms, 600ms, 300ms);
    // Probes by the back-off alone, so the back-off's reset shows: with the
    // game's measured work taken into account, full rate that failed is not
    // probed again at the same work.
    FrameGenAutoRules rules;
    rules.reach = false;
    rules.swapchain_settle = 0ms; // the test starts where a session's swapchains were just made
    presenter.SetAutoRules(rules);
    // 1.1 refreshes of work a frame: 2x, within reach of full rate (0.94),
    // where a paced runtime holds it to two refreshes a frame. Every probe
    // fails, and the back-off doubles to its longest (2.4 s).
    const auto fails_probes = PeriodsOfWork(kPeriod, 1.1);
    RunWork(*app, 6000ms, fails_probes);
    const std::uint32_t engaged = presenter.Status().multiplier;
    // A heavy scene: up to 4x.
    RunWork(*app, 8000ms, PeriodsOfWork(kPeriod, 4.0), [&](const XrFrameState&) {
        return presenter.Status().multiplier == 4 && presenter.Status().threaded;
    });
    const std::uint32_t climbed = presenter.Status().multiplier;
    Check(!presenter.Toggle(), name + ": turned off");
    RunWork(*app, 300ms, kLightWork);
    Check(!presenter.Status().threaded, name + ": turned off, frames pass straight through");
    Check(presenter.Toggle(), name + ": turned on");
    const std::uint32_t fresh = presenter.Status().multiplier;
    // The game as it was before the heavy scene: 2x again, never above it,
    // and probed as soon as a fresh back-off allows (settle, steady and 0.3 s,
    // not the 2.4 s the failed probes had left).
    std::uint32_t highest = 0;
    std::optional<TimePoint> at_2x;
    double probed_after = -1.0;
    RunWork(*app, 5000ms, fails_probes, [&](const XrFrameState&) {
        const std::uint32_t multiplier = presenter.Status().multiplier;
        const auto now = std::chrono::steady_clock::now();
        highest = std::max(highest, multiplier);
        if (!at_2x && multiplier == 2) at_2x = now;
        if (at_2x && multiplier == 1) {
            probed_after = Seconds(now - *at_2x);
            return true;
        }
        return false;
    });
    presenter.Stop();
    const std::string said = AutoLines(log);
    if (std::getenv("FG_TEST_STATS")) std::cerr << name << ": probed after " << probed_after << " s" << said << "\n";
    Check(engaged == 2 && climbed == 4,
          name + ": the game engaged at 2x and a heavy scene took it to 4x (" + std::to_string(engaged) + "x, " +
              std::to_string(climbed) + "x" + said + ")");
    Check(fresh == 1, name + ": turned on again, Auto is back at full rate (" + std::to_string(fresh) + "x)");
    Check(at_2x && highest == 2,
          name + ": it engages at the multiplier the game needs now, not the one from before (" +
              std::to_string(highest) + "x at the highest" + said + ")");
    Check(probed_after > 0.0 && probed_after < 1.9,
          name + ": and probes after the first back-off, not the one failed probes had left (" +
              std::to_string(probed_after) + " s" + said + ")");
    Check(!runtime.ordering_violation && !g_release_violation, name + ": calls stayed ordered");
}

// A game on Frame rate "Auto" against a paced runtime, presenting just in
// time, with a log of its own.
struct AutoGame {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    SessionLog log;
    std::unique_ptr<App> owned;
    App* app{nullptr};

    AutoGame(const std::string& log_name, const FrameGenAutoRules& rules,
             FrameGenSynthesisMode mode = FrameGenSynthesisMode::kInterpolate)
        : log(log_name) {
        runtime.paced = true;
        StartJit(presenter, gpu, mode, FrameGenMultiplier::kAuto, app, runtime, owned, log.logger.get());
        presenter.SetAutoRules(rules);
        // As in a session: Auto judges the game's frames once its swapchains
        // have been there a while, not the frames right after they were made.
        presenter.SetEngagementPolicy(3, 2500ms);
    }
    std::uint32_t Multiplier() { return presenter.Status().multiplier; }
};

// As RunWork, ending each frame with its projection layer or with no layer
// at all (a loading screen, a menu).
int RunGame(App& app, std::chrono::milliseconds duration, const std::vector<std::chrono::microseconds>& work,
            bool layers, const std::function<bool(const XrFrameState&)>& each = {}) {
    const auto start = std::chrono::steady_clock::now();
    int frames = 0;
    while (std::chrono::steady_clock::now() - start < duration) {
        const XrFrameState state = app.Wait();
        app.Begin();
        SleepPrecise(std::chrono::steady_clock::now() + work[static_cast<std::size_t>(frames) % work.size()]);
        app.Release();
        Check(XR_SUCCEEDED(app.End(state.predictedDisplayTime, layers)), "game: end");
        ++frames;
        if (each && each(state)) break;
    }
    return frames;
}

// Frames that say nothing about the game's load stay out of Auto's cadence
// (Star Citizen, 2026-11-21: four switches to theater mode and back, quads
// only for 5 to 25 s each, cost a step to 3x and 80 s at 24 fps each): a
// stretch of frames without a projection layer, late at 2x, does not step
// Auto up, and the game returning from it keeps the multiplier it had. Nor
// do the first frame after a pause, or frames late while the game makes
// swapchains. With the rule off each steps up as before.
void TestAutoCadenceLeavesOutUnrelatedFrames() {
    const XrSwapchain extra = reinterpret_cast<XrSwapchain>(0x7717);
    struct Scenario {
        const char* name;
        std::vector<std::chrono::microseconds> work; // the stretch's frames
        bool layers;
        int swapchain_every; // frames between swapchains made (0: none)
    };
    const std::vector<Scenario> scenarios = {
        // Over three refreshes of work a frame: late at 2x.
        {"no projection layer", PeriodsOfWork(kPeriod, 3.4), false, 0},
        // A pause is 250 ms or longer here; three a second, the frames
        // between on time.
        {"pauses", {256ms, 2ms, 2ms}, true, 0},
        // Two frames of 150 ms (no pause) as each swapchain is made.
        {"swapchains", {150ms, 150ms, 2ms, 2ms}, true, 4},
    };
    for (const Scenario& scenario : scenarios) {
        for (const bool filter : {true, false}) {
            const std::string name =
                std::string("auto cadence, ") + scenario.name + (filter ? "" : ", rule off");
            FrameGenAutoRules rules = AutoRulesOff();
            rules.cadence_filter = filter;
            AutoGame game("auto-cadence", rules);
            // No probe down by itself within the test.
            game.presenter.SetAutoPolicy(300ms, 500ms, 600ms, 30s);
            game.presenter.SetSummaryInterval(500ms);
            const auto holds_2x = PeriodsOfWork(kPeriod, 1.6);
            RunWork(*game.app, 5000ms, holds_2x);
            const std::uint32_t engaged = game.Multiplier();
            std::uint32_t highest = engaged;
            int frames = 0;
            RunGame(*game.app, 3000ms, scenario.work, scenario.layers, [&](const XrFrameState&) {
                highest = std::max(highest, game.Multiplier());
                if (scenario.swapchain_every && ++frames % scenario.swapchain_every == 0) {
                    game.presenter.TrackSwapchain(extra, kFormat, 1, kAppUsage);
                }
                return false;
            });
            // Back in the scene it left.
            std::uint32_t highest_after = game.Multiplier();
            RunWork(*game.app, 1500ms, holds_2x, [&](const XrFrameState&) {
                highest_after = std::max(highest_after, game.Multiplier());
                return false;
            });
            const FrameGenStatus status = game.presenter.Status();
            game.presenter.Stop();
            const std::string said = AutoLines(game.log);
            const std::string left = std::to_string(status.auto_left_no_projection) + "/" +
                                     std::to_string(status.auto_left_pause) + "/" +
                                     std::to_string(status.auto_left_swapchain);
            if (std::getenv("FG_TEST_STATS")) {
                std::cerr << name << ": highest " << highest << "x, then " << highest_after << "x, left out " << left
                          << said << "\n";
            }
            Check(engaged == 2, name + ": the game engages at 2x (" + std::to_string(engaged) + "x" + said + ")");
            if (filter) {
                Check(highest == 2 && highest_after == 2,
                      name + ": the stretch does not step Auto up, and it resumes at the multiplier it had (" +
                          std::to_string(highest) + "x, then " + std::to_string(highest_after) + "x" + said + ")");
                const std::uint64_t counted = !scenario.layers          ? status.auto_left_no_projection
                                              : scenario.swapchain_every ? status.auto_left_swapchain
                                                                         : status.auto_left_pause;
                Check(counted >= 5, name + ": its frames are counted as left out (" + left + ")");
                // The 30 s line says how many, by reason.
                bool summarized = false;
                for (const std::string& line : game.log.Lines("Frame Generation: multiplier=")) {
                    const std::size_t at = line.find(", autoLeftOut=");
                    if (at == std::string::npos) continue;
                    const std::string counts = line.substr(at + 14, line.find_first_of(",.", at + 14) - at - 14);
                    summarized = summarized || counts != "0/0/0";
                }
                Check(summarized, name + ": the summary counts them");
                if (!scenario.layers) {
                    Check(!game.log.Lines(", noProjection=").empty() &&
                              std::any_of(game.log.Lines(", noProjection=").begin(), game.log.Lines(", noProjection=").end(),
                                          [](const std::string& line) {
                                              return line.find(", noProjection=0,") == std::string::npos;
                                          }),
                          name + ": and the frames without a projection layer");
                }
            } else {
                Check(highest >= 3,
                      name + ": every frame counted, the stretch steps Auto up (" + std::to_string(highest) + "x" +
                          said + ")");
                Check(status.auto_left_no_projection + status.auto_left_pause + status.auto_left_swapchain == 0,
                      name + ": nothing is left out (" + left + ")");
            }
            Check(!game.runtime.ordering_violation && !g_release_violation, name + ": calls stayed ordered");
        }
    }
}

// Auto's judgements about the game's rate, quick: below the refresh rate
// 0.6 s engages, after a 0.25 s settle.
FrameGenDynamicPolicy QuickAutoRate() {
    FrameGenDynamicPolicy policy;
    policy.engage_after = 600ms;
    policy.settle = 250ms;
    return policy;
}

// Auto stood by while the game ran below the refresh rate without any frame
// taking over 1.25 refreshes (Star Citizen at 53 to 67 fps on a 72 Hz
// headset, 2026-11-21: six minutes with 30 s of generated frames, the log
// saying "the application holds full refresh"). It engages below 90% of the
// refresh rate as Dynamic does: a game at 86% (one frame in six takes two
// refreshes, 17% late) gets 2x. With the rule off it stands by as before,
// and the log no longer says it holds full refresh.
void TestAutoEngagesBelowRefresh() {
    struct Scenario {
        const char* name;
        std::vector<int> ticks;
        bool engage_below;
    };
    const std::vector<Scenario> scenarios = {
        {"86% of the refresh rate", {1, 1, 1, 1, 1, 2}, true},
        {"86% of the refresh rate, rule off", {1, 1, 1, 1, 1, 2}, false},
        {"the refresh rate", {1}, true},
    };
    for (const Scenario& scenario : scenarios) {
        const std::string name = std::string("auto below refresh, ") + scenario.name;
        FrameGenAutoRules rules = AutoRulesOff();
        rules.engage_below = scenario.engage_below;
        AutoGame game("auto-below", rules);
        game.presenter.SetAutoPolicy(300ms, 500ms, 600ms, 30s);
        game.presenter.SetDynamicPolicy(QuickAutoRate());
        // Standing by begins once the game's rate is known (and its
        // swapchains have been there a while, as for every AutoGame).
        std::uint32_t highest = 0;
        std::optional<TimePoint> engaged;
        const auto started = std::chrono::steady_clock::now();
        // The status file's threshold at full rate: 90% of the refresh rate
        // with the rule, 80% (frames of 1.25 refreshes) without.
        game.app->Frame();
        const FrameGenStatus first = game.presenter.Status();
        const double grid_hz = first.grid_period_ns > 0 ? 1e9 / static_cast<double>(first.grid_period_ns) : 0.0;
        Check(std::abs(first.auto_step_up_below_fps - grid_hz * (scenario.engage_below ? 0.9 : 0.8)) < 0.01,
              name + ": at full rate the status says it steps up below " +
                  std::to_string(first.auto_step_up_below_fps) + " fps");
        // A frame of one refresh does 4 ms of work, and one of n refreshes
        // n - 0.5 refreshes of it, not each its refreshes less 3 ms
        // (RunTicks): on a hosted CI runner over 3 ms went to the calls
        // around the work, the frame of two refreshes asked for its next
        // frame a refresh later, and the frame after it read as late too
        // (37% of frames, over Auto's 30%, in three runs): Auto engaged for
        // lateness, before the game's rate was judged or with the rule off.
        // Half a refresh to spare either way, only the frame of two
        // refreshes is late.
        std::vector<std::chrono::microseconds> work;
        for (const int tick : scenario.ticks) {
            work.push_back(tick == 1 ? std::chrono::microseconds(4ms)
                                     : std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::nanoseconds(
                                           (2 * tick - 1) * game.app->runtime.period / 2)));
        }
        RunWork(*game.app, 6000ms, work, [&](const XrFrameState&) {
            const std::uint32_t multiplier = game.Multiplier();
            highest = std::max(highest, multiplier);
            if (!engaged && multiplier >= 2) engaged = std::chrono::steady_clock::now();
            return false;
        });
        const FrameGenStatus status = game.presenter.Status();
        game.presenter.Stop();
        const std::string said = AutoLines(game.log);
        const bool slow = scenario.ticks.size() > 1;
        if (std::getenv("FG_TEST_STATS")) {
            std::cerr << name << ": highest " << highest << "x"
                      << (engaged ? " after " + std::to_string(Seconds(*engaged - started)) + " s" : std::string()) << said
                      << "\n";
            for (const std::string& line : game.log.Lines("standing by")) std::cerr << "  " << line << "\n";
        }
        if (slow && scenario.engage_below) {
            Check(highest == 2 && status.multiplier == 2 && status.threaded,
                  name + ": Auto engages at 2x and stays (" + std::to_string(highest) + "x" + said + ")");
            Check(game.log.Lines("the game ran at").size() == 1 && game.log.Lines("% of frames late").empty(),
                  name + ": the log says the game's rate was why" + said);
        } else {
            Check(highest == 1, name + ": Auto stands by (" + std::to_string(highest) + "x" + said + ")");
        }
        // "holds full refresh" only for a game that does.
        const std::size_t holds = game.log.Lines("the application holds full refresh").size();
        const std::size_t runs = game.log.Lines("standing by: the application runs at").size();
        Check(slow ? holds == 0 : holds >= 1 && runs == 0,
              name + ": the stand-by line says what the game does (" + std::to_string(holds) + " hold, " +
                  std::to_string(runs) + " run at)");
        if (slow && !scenario.engage_below) {
            Check(runs >= 1, name + ": standing by below the refresh rate, the log gives the game's rate");
        }
        Check(!game.runtime.ordering_violation && !g_release_violation, name + ": calls stayed ordered");
    }
}

// As RunTicks while Auto is at full rate (each frame takes ticks[i % size]
// refreshes against the paced runtime); held at a multiplier the game has
// room to spare and its frames take `held` each, evenly.
int RunTicksAtFullRate(AutoGame& game, std::chrono::milliseconds duration, const std::vector<int>& ticks,
                       std::chrono::microseconds held, const std::function<bool(const XrFrameState&)>& each = {}) {
    const auto start = std::chrono::steady_clock::now();
    int frames = 0;
    while (std::chrono::steady_clock::now() - start < duration) {
        const XrFrameState state = game.app->Wait();
        game.app->Begin();
        const int tick = ticks[static_cast<std::size_t>(frames) % ticks.size()];
        const auto work = game.Multiplier() >= 2
                              ? held
                              : std::chrono::duration_cast<std::chrono::microseconds>(
                                    std::chrono::nanoseconds(tick * game.runtime.period)) -
                                    3ms;
        SleepPrecise(std::chrono::steady_clock::now() + work);
        game.app->Release();
        Check(XR_SUCCEEDED(game.app->End(state.predictedDisplayTime)), "ticks at full rate: end");
        ++frames;
        if (each && each(state)) break;
    }
    return frames;
}

// Frames stalled around a swapchain change are not the game's rate either: a
// game below the refresh rate while it makes a swapchain every second (a
// switch of modes, its swapchains made over a few seconds) is not engaged for
// while that lasts. One that keeps at it past swapchain_churn_max is judged as
// any game: making swapchains is then how it runs, not a switch.
void TestAutoRateWaitsForSwapchains() {
    const std::string name = "auto below refresh, swapchains being made";
    const XrSwapchain extra = reinterpret_cast<XrSwapchain>(0x7718);
    FrameGenAutoRules rules = AutoRulesOff();
    rules.cadence_filter = true;
    rules.engage_below = true;
    rules.swapchain_churn_max = 6000ms;
    AutoGame game("auto-below-swapchains", rules);
    game.presenter.SetAutoPolicy(300ms, 500ms, 600ms, 30s);
    game.presenter.SetDynamicPolicy(QuickAutoRate());
    const auto started = std::chrono::steady_clock::now();
    auto made = started;
    std::optional<TimePoint> engaged;
    // 86% of the refresh rate throughout, a swapchain every 900 ms.
    RunTicks(*game.app, 11000ms, {1, 1, 1, 1, 1, 2}, [&](const XrFrameState&) {
        const auto now = std::chrono::steady_clock::now();
        if (now - made >= 900ms) {
            made = now;
            game.presenter.TrackSwapchain(extra, kFormat, 1, kAppUsage);
        }
        if (!engaged && game.Multiplier() >= 2) engaged = now;
        return engaged.has_value();
    });
    game.presenter.Stop();
    const std::string said = AutoLines(game.log);
    const std::string when = engaged ? std::to_string(Seconds(*engaged - started)) + " s" : std::string("never");
    if (std::getenv("FG_TEST_STATS")) std::cerr << name << ": engaged after " << when << said << std::endl;
    Check(engaged && Seconds(*engaged - started) > 5.0,
          name + ": not engaged while the swapchains are a switch of modes (" + when + said + ")");
    Check(engaged && Seconds(*engaged - started) < 10.5,
          name + ": engaged once making them is how the game runs (" + when + said + ")");
    Check(!game.runtime.ordering_violation && !g_release_violation, name + ": calls stayed ordered");
}

// A profile's lowest rate for Auto (autoLowestRate "2x"; spinfusor_,
// 2026-11-21: "FG turns off too soon (when the game frame rate is 65) but it
// causes stutter"): a game that holds the refresh rate by itself is engaged
// at 2x all the same, at once, and never probed back to full rate, with every
// rule on and probes due within the second. Without it the same game stands
// by. Turned off while it runs, Auto probes full rate as before and holds.
void TestAutoLowestRate() {
    for (const bool lowest : {true, false}) {
        const std::string name = std::string("auto lowest rate") + (lowest ? "" : ", off");
        AutoGame game("auto-lowest", FrameGenAutoRules{});
        game.presenter.SetAutoPolicy(300ms, 500ms, 600ms, 800ms);
        game.presenter.SetDynamicPolicy(QuickAutoRate());
        FrameGenResolvedSettings settings;
        settings.enabled = true;
        settings.synthesis_mode = FrameGenSynthesisMode::kInterpolate;
        settings.multiplier = FrameGenMultiplier::kAuto;
        settings.auto_lowest_multiplier = lowest ? 2 : 1;
        game.presenter.Configure(settings);
        std::uint32_t highest = 0;
        std::optional<TimePoint> engaged;
        int at_full_rate_after = 0;
        const auto started = std::chrono::steady_clock::now();
        RunTicksAtFullRate(game, 7000ms, {1}, 4ms, [&](const XrFrameState&) {
            const std::uint32_t multiplier = game.Multiplier();
            highest = std::max(highest, multiplier);
            if (!engaged && multiplier >= 2) engaged = std::chrono::steady_clock::now();
            if (engaged && multiplier < 2) ++at_full_rate_after;
            return false;
        });
        const FrameGenStatus status = game.presenter.Status();
        const std::string ran = std::to_string(highest) + "x" +
                                (engaged ? " after " + std::to_string(Seconds(*engaged - started)) + " s" : std::string()) +
                                ", " + std::to_string(at_full_rate_after) + " frames at full rate after";
        if (!lowest) {
            game.presenter.Stop();
            if (std::getenv("FG_TEST_STATS")) std::cerr << name << ": " << ran << AutoLines(game.log) << std::endl;
            Check(highest == 1, name + ": a game holding the refresh rate stands by (" + ran + AutoLines(game.log) + ")");
            continue;
        }
        // Turned off in the app while the game runs: full rate is probed, and
        // holds (a second and a half there is past a probe's confirmation).
        settings.auto_lowest_multiplier = 1;
        game.presenter.Configure(settings);
        std::optional<TimePoint> at_full_rate;
        bool full_rate = false;
        RunTicksAtFullRate(game, 12000ms, {1}, 4ms, [&](const XrFrameState&) {
            const auto now = std::chrono::steady_clock::now();
            if (game.Multiplier() >= 2) {
                at_full_rate.reset();
            } else if (!at_full_rate) {
                at_full_rate = now;
            }
            full_rate = at_full_rate && Seconds(now - *at_full_rate) >= 1.5;
            return full_rate;
        });
        game.presenter.Stop();
        const std::string said = AutoLines(game.log);
        if (std::getenv("FG_TEST_STATS")) std::cerr << name << ": " << ran << said << std::endl;
        Check(engaged && Seconds(*engaged - started) < 5.0 && highest == 2 && status.multiplier == 2,
              name + ": a game holding the refresh rate is engaged at 2x (" + ran + said + ")");
        Check(at_full_rate_after == 0, name + ": and never goes back to full rate (" + ran + said + ")");
        Check(game.log.Lines("(the profile's lowest rate)").size() == 1, name + ": the log says why" + said);
        Check(status.auto_step_down_above_fps == 0.0,
              name + ": the status gives no rate to step down above (" +
                  std::to_string(status.auto_step_down_above_fps) + ")");
        Check(full_rate && !game.log.Lines("stays at full rate: the probe held").empty(),
              name + ": turned off, Auto probes full rate and stays" + said);
        Check(!game.log.Lines("lowest rate off").empty(), name + ": and the log says it was turned off" + said);
        Check(!game.runtime.ordering_violation && !g_release_violation, name + ": calls stayed ordered");
    }
}

// A game hovering at the threshold (87.5% and 92% of the refresh rate by
// turns at full rate; held at 2x it has room to spare and runs evenly)
// engages once and stays engaged: a probe at full rate holds only
// above 95%, so each fails and the next waits longer. Without that margin a
// probe would hold through a 92% turn, the back-off would start over, and
// the next 87.5% turn would engage again (Star Citizen, 2026-11-21, 07:57 to
// 08:03: 2x for 10 to 80 s at a time with 6 to 21 s standing by between).
// (Turns at 89% measured 80.9 fps against the 81.0 threshold, and on a
// hosted CI runner neither turn before 8 s stayed below it for long enough
// to engage.)
//
// With the game's measured work taken into account as well, the first
// engagement already shows full rate does not hold at that work: it is not
// probed at all while the work stays what it was.
void AutoHovers(bool reach) {
    const std::string name = std::string("auto hovering at the threshold") + (reach ? "" : ", by the margin alone");
    FrameGenAutoRules rules;
    rules.reach = reach;
    AutoGame game("auto-hover", rules);
    game.presenter.SetAutoPolicy(300ms, 500ms, 1500ms, 1500ms);
    game.presenter.SetDynamicPolicy(QuickAutoRate());
    std::optional<TimePoint> engaged;
    std::uint32_t last = 1;
    int probes = 0;
    TimePoint at_full_rate_since{};
    double full_rate_s = 0.0;
    const auto each = [&](const XrFrameState&) {
        const auto now = std::chrono::steady_clock::now();
        const std::uint32_t multiplier = game.Multiplier();
        if (!engaged && multiplier >= 2) engaged = now;
        if (engaged && multiplier == 1 && last >= 2) {
            ++probes;
            at_full_rate_since = now;
        }
        if (engaged && multiplier >= 2 && last == 1 && at_full_rate_since != TimePoint{}) {
            full_rate_s += Seconds(now - at_full_rate_since);
        }
        last = multiplier;
        return false;
    };
    const auto started = std::chrono::steady_clock::now();
    for (int turn = 0; turn < 6; ++turn) {
        RunTicksAtFullRate(game, 1500ms, {1, 1, 1, 1, 1, 1, 2}, 4ms, each);                // 87.5%
        RunTicksAtFullRate(game, 1500ms, {1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 2}, 4ms, each); // 92%
    }
    // A probe under way as the turns end fails as the others did.
    RunTicksAtFullRate(game, 3000ms, {1, 1, 1, 1, 1, 1, 2}, 4ms, [&](const XrFrameState& state) {
        each(state);
        return game.Multiplier() == 2;
    });
    const double ran = Seconds(std::chrono::steady_clock::now() - started);
    const std::uint32_t ended = game.Multiplier();
    game.presenter.Stop();
    const std::string said = AutoLines(game.log);
    if (std::getenv("FG_TEST_STATS")) {
        std::cerr << name << ": " << probes << " probes, " << full_rate_s << " s of " << ran
                  << " s at full rate after engaging" << said << "\n";
    }
    Check(engaged && Seconds(*engaged - started) < 8.0 && ended == 2,
          name + ": it engages at 2x (" + std::to_string(ended) + "x" + said + ")");
    // Every return to 2x after the first is a failed probe's (its line names
    // the longer wait): none held, so the back-off never started over.
    const std::vector<std::string> ups = game.log.Lines("automatic multiplier full rate -> 2x");
    const auto failed = std::count_if(ups.begin(), ups.end(), [](const std::string& line) {
        return line.find("next probe in") != std::string::npos;
    });
    Check(!ups.empty() && failed == static_cast<std::ptrdiff_t>(ups.size()) - 1 &&
              game.log.Lines("stays at full rate").empty(),
          name + ": no probe at full rate holds (" + std::to_string(ups.size()) + " engagements, " +
              std::to_string(failed) + " of them failed probes" + said + ")");
    if (reach) {
        // No probe after the engagement showed it; one at most where a frame
        // of the test's own (a busy machine) had the engagement put down to
        // a hitch, and the probe then showed it.
        Check(probes <= 1 && game.log.Lines("stays at 2x: full rate did not hold").size() == 1,
              name + ": full rate is not probed while the game's work is what it engaged at (" +
                  std::to_string(probes) + " probes" + said + ")");
    } else {
        Check(probes >= 1 && probes <= 4 && full_rate_s < 0.3 * ran,
              name + ": it stays engaged (" + std::to_string(probes) + " probes, " + std::to_string(full_rate_s) +
                  " s at full rate" + said + ")");
    }
    Check(!game.runtime.ordering_violation && !g_release_violation, name + ": calls stayed ordered");
}

void TestAutoHoversByMarginAlone() {
    AutoHovers(false);
}

void TestAutoHoversWithoutFlapping() {
    AutoHovers(true);
}

// A game its GPU holds to about 83% of the refresh rate (60 fps on a 72 Hz
// headset), with 2 ms of its own time a frame: no frame takes 1.25
// refreshes, and its own time is within reach of full rate. Auto engages at
// 2x for its rate, and does not probe full rate, where the GPU still could
// not keep up (Star Citizen, 2026-11-21: 36 of 42 probes failed, each a
// presenter stop and start; GTAVXR: 22 of 22): the engagement showed full
// rate does not hold at this work, and neither measure of it has come down.
// A lighter scene is probed and held. Without the reach rule it probes at
// every back-off; without the rate rule it never engages.
void TestAutoGpuBoundNotProbedToFullRate() {
    struct Scenario {
        const char* name;
        bool engage_below;
        bool reach;
    };
    const std::vector<Scenario> scenarios = {
        {"all rules", true, true},
        {"reach rule off", true, false},
        {"rate rule off", false, true},
    };
    for (const Scenario& scenario : scenarios) {
        const std::string name = std::string("auto GPU-bound below refresh, ") + scenario.name;
        FrameGenAutoRules rules;
        rules.engage_below = scenario.engage_below;
        rules.reach = scenario.reach;
        AutoGame game("auto-gpu-bound", rules);
        game.presenter.SetAutoPolicy(300ms, 500ms, 1500ms, 500ms);
        game.presenter.SetDynamicPolicy(QuickAutoRate());
        game.gpu.game_gpu = std::chrono::microseconds(static_cast<long long>(static_cast<double>(kPeriod) / 1e3 / 0.83));
        game.gpu.frames_ahead = 2;
        game.app->before_release = [&] { game.gpu.GameFrame(); };
        std::uint32_t last = 1;
        std::uint32_t highest = 1;
        int probes = 0;
        const auto count = [&](const XrFrameState&) {
            const std::uint32_t multiplier = game.Multiplier();
            probes += multiplier == 1 && last >= 2 ? 1 : 0;
            last = multiplier;
            highest = std::max(highest, multiplier);
            return false;
        };
        RunWork(*game.app, 5000ms, {2ms}, count);
        // The highest it reached: without the reach rule a probe at full rate
        // may be under way at this moment.
        const std::uint32_t engaged = highest;
        RunWork(*game.app, 7000ms, {2ms}, count);
        const int heavy_probes = probes;
        // A lighter scene: its GPU work a third.
        {
            std::scoped_lock lock(game.gpu.timeline_mutex);
            game.gpu.game_gpu = 4ms;
        }
        RunWork(*game.app, 5000ms, {2ms}, [&](const XrFrameState& state) {
            count(state);
            return false;
        });
        const std::uint32_t lighter = game.Multiplier();
        game.presenter.Stop();
        const std::string said = AutoLines(game.log);
        if (std::getenv("FG_TEST_STATS")) {
            std::cerr << name << ": " << heavy_probes << " probes, then " << lighter << "x" << said << "\n";
            for (const std::string& line : game.log.Lines("stays at")) std::cerr << "  " << line << "\n";
        }
        if (!scenario.engage_below) {
            Check(engaged == 1 && heavy_probes == 0,
                  name + ": Auto stands by at 83% of the refresh rate as before (" + std::to_string(engaged) + "x" +
                      said + ")");
            continue;
        }
        Check(engaged == 2, name + ": Auto engages at 2x (" + std::to_string(engaged) + "x" + said + ")");
        if (scenario.reach) {
            Check(heavy_probes == 0,
                  name + ": full rate is not probed while the GPU could not hold it (" +
                      std::to_string(heavy_probes) + " probes" + said + ")");
            Check(game.log.Lines("stays at 2x: full rate did not hold").size() == 1 &&
                      game.log.Lines("GPU pending a frame").size() >= 1,
                  name + ": the log says once why no probe comes, with both measures" + said);
            Check(lighter == 1 && game.log.Lines("stays at full rate: the probe held").size() == 1,
                  name + ": a lighter scene is probed and holds full rate (" + std::to_string(lighter) + "x" + said +
                      ")");
        } else {
            Check(heavy_probes >= 2,
                  name + ": full rate is probed at every back-off (" + std::to_string(heavy_probes) + " probes" +
                      said + ")");
        }
        Check(!game.runtime.ordering_violation && !g_release_violation, name + ": calls stayed ordered");
    }
}

// Auto at 3x behind a long back-off, the game's work far inside 2x (Star
// Citizen, 2026-11-21, 07:53:41: 80 s at 24 fps with 12 ms of own time a
// frame and the GPU at 44%, after a step up for a hitch): once its frames
// run steady it probes 2x without waiting the back-off out, and holds it.
// Without the reach rule it stays at 3x for the back-off.
void TestAutoProbesDownEarly() {
    for (const bool reach : {true, false}) {
        const std::string name = std::string("auto early probe") + (reach ? "" : ", rule off");
        FrameGenAutoRules rules;
        rules.reach = reach;
        AutoGame game("auto-early", rules);
        // A back-off far longer than the test.
        game.presenter.SetAutoPolicy(300ms, 500ms, 600ms, 60s);
        game.presenter.SetDynamicPolicy(QuickAutoRate());
        game.gpu.game_gpu = 8ms;
        game.gpu.frames_ahead = 4;
        game.app->before_release = [&] { game.gpu.GameFrame(); };
        // 2.6 refreshes of work a frame: late at 2x, held at 3x.
        RunWork(*game.app, 8000ms, PeriodsOfWork(kPeriod, 2.6), [&](const XrFrameState&) {
            return game.Multiplier() == 3 && game.presenter.Status().threaded;
        });
        const std::uint32_t climbed = game.Multiplier();
        // The scene gets light: 6 ms of own time and 8 ms on the GPU a
        // frame, where 2x allows 22.2 ms.
        const auto lightened = std::chrono::steady_clock::now();
        double down_after = -1.0;
        std::uint32_t lowest = climbed, highest_after = 0;
        RunWork(*game.app, 5000ms, {6ms}, [&](const XrFrameState&) {
            const std::uint32_t multiplier = game.Multiplier();
            if (down_after < 0.0 && multiplier < 3) {
                down_after = Seconds(std::chrono::steady_clock::now() - lightened);
            }
            lowest = std::min(lowest, multiplier);
            if (down_after >= 0.0) highest_after = std::max(highest_after, multiplier);
            return false;
        });
        const std::uint32_t ended = game.Multiplier();
        game.presenter.Stop();
        const std::string said = AutoLines(game.log);
        if (std::getenv("FG_TEST_STATS")) {
            std::cerr << name << ": down after " << down_after << " s, lowest " << lowest << "x" << said << "\n";
        }
        Check(climbed == 3, name + ": a heavy scene takes it to 3x (" + std::to_string(climbed) + "x" + said + ")");
        if (reach) {
            Check(down_after > 0.0 && down_after < 3.0 && ended == 2 && highest_after == 2,
                  name + ": with its work far inside 2x it probes 2x within seconds and holds it (" +
                      std::to_string(down_after) + " s, " + std::to_string(ended) + "x" + said + ")");
            Check(game.log.Lines("probing a lower multiplier early:").size() == 1 &&
                      game.log.Lines("stays at 2x: the probe held").size() == 1,
                  name + ": the log gives the estimate that allowed the probe" + said);
        } else {
            Check(lowest == 3 && ended == 3,
                  name + ": it stays at 3x for the back-off (" + std::to_string(lowest) + "x" + said + ")");
        }
        Check(!game.runtime.ordering_violation && !g_release_violation, name + ": calls stayed ordered");
    }
}

// One hitch at 2x: a frame of 0.7 s, then four frames of 36 ms as the game
// catches up (late at 2x), then its steady 6 ms again.
void RunHitch(AutoGame& game) {
    const std::vector<std::chrono::microseconds> work = {700ms, 36ms, 36ms, 36ms, 36ms};
    for (const std::chrono::microseconds frame : work) {
        const XrFrameState state = game.app->Wait();
        game.app->Begin();
        SleepPrecise(std::chrono::steady_clock::now() + frame);
        game.app->Release();
        Check(XR_SUCCEEDED(game.app->End(state.predictedDisplayTime)), "hitch: end");
    }
}

// A hitch steps Auto up (the few frames a second holds after it are mostly
// late), and Auto then held the game at the higher multiplier for the whole
// back-off, which failed probes at full rate had doubled to its longest
// (Star Citizen, 2026-11-21, 07:53:41: 80 s at 24 fps after 0.5 s hitches,
// with 12 ms of own time a frame). A step up put down to a hitch is checked
// again after a few seconds: the game is back at 2x within seconds. A second
// hitch soon after backs off as sustained lateness does. With the rule off
// the step waits out the back-off.
void TestAutoHitchStepsBackSoon() {
    struct Scenario {
        const char* name;
        bool reach;
        bool cause_backoff;
    };
    const std::vector<Scenario> scenarios = {
        {"all rules", true, true},
        {"by its cause alone", false, true},
        {"rule off", false, false},
    };
    for (const Scenario& scenario : scenarios) {
        const std::string name = std::string("auto hitch, ") + scenario.name;
        FrameGenAutoRules rules;
        rules.reach = scenario.reach;
        rules.cause_backoff = scenario.cause_backoff;
        rules.transient_recheck = 500ms;
        rules.transient_spacing = 20s;
        AutoGame game("auto-hitch", rules);
        // A back-off far longer than the test, as failed probes leave it.
        game.presenter.SetAutoPolicy(300ms, 500ms, 600ms, 60s);
        game.presenter.SetDynamicPolicy(QuickAutoRate());
        RunWork(*game.app, 7000ms, PeriodsOfWork(kPeriod, 1.6),
                [&](const XrFrameState&) { return game.Multiplier() == 2 && game.presenter.Status().threaded; });
        RunWork(*game.app, 1500ms, {6ms});
        const std::uint32_t steady = game.Multiplier();
        RunHitch(game);
        const auto hitched = std::chrono::steady_clock::now();
        std::uint32_t highest = game.Multiplier();
        double back_after = -1.0;
        RunWork(*game.app, 5000ms, {6ms}, [&](const XrFrameState&) {
            const std::uint32_t multiplier = game.Multiplier();
            highest = std::max(highest, multiplier);
            if (back_after < 0.0 && highest >= 3 && multiplier == 2) {
                back_after = Seconds(std::chrono::steady_clock::now() - hitched);
            }
            return false;
        });
        const std::uint32_t settled = game.Multiplier();
        // A second hitch within the spacing.
        std::uint32_t second_lowest = 0;
        double second_back_after = -1.0;
        if (scenario.cause_backoff && !scenario.reach) {
            RunHitch(game);
            const auto again = std::chrono::steady_clock::now();
            std::uint32_t second_highest = game.Multiplier();
            RunWork(*game.app, 4000ms, {6ms}, [&](const XrFrameState&) {
                const std::uint32_t multiplier = game.Multiplier();
                second_highest = std::max(second_highest, multiplier);
                if (second_highest >= 3) {
                    second_lowest = second_lowest ? std::min(second_lowest, multiplier) : multiplier;
                    if (second_back_after < 0.0 && multiplier == 2) {
                        second_back_after = Seconds(std::chrono::steady_clock::now() - again);
                    }
                }
                return false;
            });
        }
        game.presenter.Stop();
        const std::string said = AutoLines(game.log);
        if (std::getenv("FG_TEST_STATS")) {
            std::cerr << name << ": up to " << highest << "x, back after " << back_after << " s; second hitch lowest "
                      << second_lowest << "x" << said << "\n";
        }
        Check(steady == 2, name + ": the game holds 2x (" + std::to_string(steady) + "x" + said + ")");
        Check(highest == 3, name + ": the hitch steps Auto up to 3x (" + std::to_string(highest) + "x" + said + ")");
        Check(game.log.Lines("cause: transient, a frame of 0.").size() >= 1,
              name + ": the log puts the step down to the hitch" + said);
        if (scenario.cause_backoff || scenario.reach) {
            Check(back_after > 0.0 && back_after < 3.5 && settled == 2,
                  name + ": it is back at 2x within seconds and stays (" + std::to_string(back_after) + " s, " +
                      std::to_string(settled) + "x" + said + ")");
        } else {
            Check(back_after < 0.0 && settled == 3,
                  name + ": it stays at 3x for the back-off (" + std::to_string(settled) + "x" + said + ")");
        }
        if (scenario.cause_backoff) {
            Check(game.log.Lines("checked again in").size() == 1,
                  name + ": the log names the short check, once" + said);
        }
        if (scenario.cause_backoff && !scenario.reach) {
            Check(second_lowest == 3 && second_back_after < 0.0 && game.log.Lines("the second within").size() == 1,
                  name + ": a second hitch soon after backs off as sustained lateness does (" +
                      std::to_string(second_lowest) + "x at the lowest" + said + ")");
        }
        Check(!game.runtime.ordering_violation && !g_release_violation, name + ": calls stayed ordered");
    }
}

// A probe's settle is 250 ms since b2ef6a8, tested with one late frame. A
// switch to a lower multiplier that costs a few late frames in a row (a
// game's frame time catching up with its new period, the runtime's
// compositor adjusting), followed by steady on-time frames, must not fail
// a probe the game can hold, nor double the next probe's wait: whether
// the burst comes at the switch or as its settle ends, and for a slow probe
// (4x -> 3x: a third as many frames in the same time) too.
void TestAutoProbeSurvivesTransitionBurst() {
    struct Burst {
        std::chrono::milliseconds after; // from the switch to the first late frame
        int frames;                      // consecutive late frames
    };
    struct Probe {
        const char* name;
        double engage_periods; // the game's work while Auto steps up to `from`
        std::uint32_t from;
        double steady_periods; // then: within reach of `to`, held there
        std::uint32_t to;
        std::vector<Burst> bursts;
    };
    const std::vector<Probe> probes = {
        {"2x -> full rate", 1.6, 2, 0.18, 1,
         {Burst{0ms, 4}, Burst{150ms, 4}, Burst{240ms, 3}, Burst{240ms, 4}, Burst{300ms, 4}, Burst{700ms, 4}}},
        {"4x -> 3x", 4.2, 4, 2.7, 3, {Burst{0ms, 4}, Burst{240ms, 4}, Burst{300ms, 4}}},
    };
    for (const FrameGenSynthesisMode mode : {FrameGenSynthesisMode::kExtrapolate, FrameGenSynthesisMode::kInterpolate}) {
        for (const Probe& probe : probes) {
            for (const Burst burst : probe.bursts) {
                const std::string name = std::string("auto probe transition burst, ") +
                                         (mode == FrameGenSynthesisMode::kExtrapolate ? "extrapolate" : "interpolate") +
                                         ", " + probe.name + ", " + std::to_string(burst.frames) + " late frames " +
                                         std::to_string(burst.after.count()) + " ms after the switch";
                SessionLog log("auto-burst");
                FrameGenPresenter presenter;
                GpuLog gpu;
                Runtime runtime;
                runtime.paced = true;
                std::unique_ptr<App> owned;
                App* app = nullptr;
                StartJit(presenter, gpu, mode, FrameGenMultiplier::kAuto, app, runtime, owned, log.logger.get());
                presenter.SetAutoPolicy(200ms, 500ms, 15s, 300ms);
                RunWork(*app, 4000ms, PeriodsOfWork(kPeriod, probe.engage_periods),
                        [&](const XrFrameState&) { return presenter.Status().multiplier == probe.from; });
                RunWork(*app, 300ms, PeriodsOfWork(kPeriod, probe.engage_periods));
                Check(presenter.Status().multiplier == probe.from,
                      name + ": starts at " + std::to_string(probe.from) + "x (" +
                          std::to_string(presenter.Status().multiplier) + "x)");
                // The production settle and confirmation; only the probe comes sooner.
                presenter.SetAutoPolicy(2s, 500ms, 15s, 300ms);
                const auto steady = PeriodsOfWork(kPeriod, probe.steady_periods);
                RunWork(*app, 6000ms, steady, [&](const XrFrameState&) { return presenter.Status().multiplier == probe.to; });
                Check(presenter.Status().multiplier == probe.to, name + ": the probe began");
                const auto switched = std::chrono::steady_clock::now();
                // No further probe in the window (5 s steady first).
                presenter.SetAutoPolicy(2s, 5000ms, 15s, 300ms);
                // Late frames take 1.25 times their refreshes and more; then
                // the steady frames, which hold the probe's rate.
                const auto late_work = PeriodsOfWork(kPeriod, 1.6 * probe.to).front();
                int late = 0;
                bool failed = false;
                while (std::chrono::steady_clock::now() - switched < 2000ms) {
                    const bool in_burst =
                        late < burst.frames && std::chrono::steady_clock::now() - switched >= burst.after;
                    const XrFrameState state = app->Wait();
                    app->Begin();
                    SleepPrecise(std::chrono::steady_clock::now() + (in_burst ? late_work : steady.front()));
                    app->Release();
                    Check(XR_SUCCEEDED(app->End(state.predictedDisplayTime)), name + ": end");
                    late += in_burst ? 1 : 0;
                    failed = failed || presenter.Status().multiplier != probe.to;
                }
                presenter.Stop();
                const std::vector<std::string> steps = log.Lines("automatic multiplier");
                std::cerr << "  " << name << ": " << (failed ? "FAILED" : "held") << " ("
                          << (steps.empty() ? std::string("no step") : steps.back()) << ")" << std::endl;
                Check(late == burst.frames, name + ": the burst ran");
                Check(!failed && log.Lines("next probe in").empty(),
                      name + ": a probe the game holds survives the burst, its backoff not doubled (" +
                          (steps.empty() ? std::string("no step") : steps.back()) + ")");
                Check(!runtime.ordering_violation && !g_release_violation, name + ": calls stayed ordered");
            }
        }
    }
}

// The same jump while Frame Generation presents (no game pause causes it
// then, but a runtime may): the presenter thread's refreshes stop advancing,
// so it stops and frames pass straight through within moments, the game never
// held for long, until the display times advance again; then it presents
// again. Fixed 2x and Dynamic alike.
void TestVarjoClockJumpWhilePresenting() {
    for (const FrameGenMultiplier multiplier : {FrameGenMultiplier::k2, FrameGenMultiplier::kDynamic}) {
        const std::string name =
            std::string("varjo clock jump while presenting, ") + (multiplier == FrameGenMultiplier::k2 ? "2x" : "dynamic");
        FrameGenPresenter presenter;
        GpuLog gpu;
        Runtime runtime;
        runtime.paced = true;
        SessionLog log(multiplier == FrameGenMultiplier::k2 ? "varjo-presenting-2x" : "varjo-presenting-dynamic");
        std::unique_ptr<App> owned;
        App* app = nullptr;
        StartJit(presenter, gpu, FrameGenSynthesisMode::kInterpolate, multiplier, app, runtime, owned,
                 log.logger.get());
        presenter.SetDynamicPolicy(GuardDynamic());
        app->eye_speed = 0.5;
        RunPipelined(*app, 1200ms, 16ms, 26ms, {}, nullptr, 8ms);
        Check(presenter.Status().threaded, name + ": presents from its own thread");
        runtime.jump_next = 2'000'000'000;
        std::chrono::steady_clock::duration gap{};
        bool stopped = false;
        const auto jumped = std::chrono::steady_clock::now();
        std::chrono::steady_clock::duration stopped_after{};
        RunPipelined(*app, 1500ms, 16ms, 26ms,
                     [&](int, const XrFrameState&) {
                         if (!stopped && !presenter.Status().threaded) {
                             stopped = true;
                             stopped_after = std::chrono::steady_clock::now() - jumped;
                         }
                     },
                     &gap, 8ms);
        Check(stopped && stopped_after < 800ms,
              name + ": the presenter thread stops soon after the display times stop advancing (" +
                  std::to_string(std::chrono::duration<double, std::milli>(stopped_after).count()) + " ms)");
        Check(gap < 400ms, name + ": the game is never held long (longest frame " +
                               std::to_string(std::chrono::duration<double, std::milli>(gap).count()) + " ms)");
        // Until the refreshes pass the runtime's last display time, nothing
        // presents again.
        bool presented_while_creeping = false;
        for (int crept_before = -1; crept_before != runtime.crept_waits &&
                                    std::chrono::steady_clock::now() - jumped < 8000ms;) {
            crept_before = runtime.crept_waits;
            RunPipelined(*app, 300ms, 16ms, 26ms,
                         [&](int, const XrFrameState&) {
                             presented_while_creeping = presented_while_creeping ||
                                                        (presenter.Status().threaded &&
                                                         presenter.Status().runtime_clock_displaced);
                         },
                         nullptr, 8ms);
        }
        Check(runtime.crept_waits > 0, name + ": the runtime's display times crept");
        Check(!presented_while_creeping, name + ": nothing presents while they creep");
        const std::uint64_t generated = presenter.Status().generated;
        RunPipelined(*app, 2500ms, 16ms, 26ms, {}, nullptr, 8ms);
        const FrameGenStatus status = presenter.Status();
        Check(status.threaded && status.generated > generated + 40,
              name + ": it presents and generates again once they advance (" +
                  std::to_string(status.generated - generated) + " frames, " + status.dynamic_reason + ")");
        presenter.Stop();
        Check(!runtime.ordering_violation && !g_release_violation, name + ": calls stayed ordered");
        Check(log.Lines("did not end within").empty(), name + ": no drain timed out");
    }
}

// Varjo's runtime after a late submission holds frames to every second
// refresh for a few, reporting twice the period (Throttle::kPeriod), then
// returns to full rate. Dynamic keeps timing the game's frames on the refresh
// grid: timed by the doubled period, they ran that much further ahead of the
// refreshes, past the real frames kept, and stayed there (nothing times a
// frame earlier than the one before), so refreshes showed the oldest kept
// frame as it is, again and again, and the guard stood down.
void TestVarjoTransientThrottle() {
    for (const FrameGenSynthesisMode mode : {FrameGenSynthesisMode::kInterpolate, FrameGenSynthesisMode::kExtrapolate}) {
        const std::string name = std::string("varjo transient throttle, ") +
                                 (mode == FrameGenSynthesisMode::kInterpolate ? "interpolate" : "extrapolate");
        FrameGenPresenter presenter;
        GpuLog gpu;
        Runtime runtime;
        runtime.paced = true;
        runtime.throttle = Runtime::Throttle::kPeriod;
        std::unique_ptr<App> owned;
        App* app = nullptr;
        StartJit(presenter, gpu, mode, FrameGenMultiplier::kDynamic, app, runtime, owned);
        presenter.SetHalvingWindow(4000ms);
        app->eye_speed = 0.5;
        RunPipelined(*app, 900ms, 16ms, 26ms, {}, nullptr, 8ms);
        Check(presenter.Status().threaded && !presenter.Status().standby, name + ": engages");
        const std::size_t first = runtime.Submissions();
        // Every 40th frame, the runtime holds frames to every second refresh
        // for the next 4 of the game's frames.
        std::vector<XrDuration> leads;
        std::vector<XrTime> times; // each real frame's display time
        RunPipelined(
            *app, 3000ms, 16ms, 26ms,
            [&](int frame, const XrFrameState& state) {
                if (frame % 40 == 0) runtime.throttled = true;
                if (frame % 40 == 4) runtime.throttled = false;
                times.push_back(state.predictedDisplayTime);
                std::scoped_lock lock(g_xr_mutex);
                if (!runtime.submitted_times.empty()) leads.push_back(state.predictedDisplayTime - runtime.submitted_times.back());
            },
            nullptr, 8ms);
        const FrameGenStatus status = presenter.Status();
        Check(status.threaded && !status.standby && !status.runtime_halving,
              name + ": stays engaged, the throttles too brief to be halving (" + status.dynamic_reason + ")");
        std::sort(leads.begin(), leads.end());
        const double median_lead = leads.empty() ? 0.0 : static_cast<double>(leads[leads.size() / 2]) / kPeriod;
        const double high_lead = leads.empty() ? 0.0 : static_cast<double>(leads[leads.size() * 9 / 10]) / kPeriod;
        Check(high_lead < median_lead + 3.0,
              name + ": the game's frames stay about as far ahead of the refreshes (median " +
                  std::to_string(median_lead) + ", 90th percentile " + std::to_string(high_lead) + " refreshes)");
        double worst = 0.0;
        const double timeline = TimelineShare(runtime, first, 30, app->eye_speed, &worst);
        // Extrapolating, a real frame later than a whole interval of its
        // varying pace holds its motion at one interval, so the refreshes it
        // repeats are a refresh off their own time. This game's 16 and 26 ms
        // frames land 2 and 2 refreshes apart in one phase and 1 and 3 in
        // another, where one refresh in four repeats (as in
        // TestJitDynamicExtrapolation): those the clamp predicts from the
        // game's own frame times are allowed besides. Without them the bar
        // failed about one run in seven on hosted CI (0.793, PR #91).
        const std::size_t refreshes = runtime.Submissions() - first;
        const double clamped = mode == FrameGenSynthesisMode::kExtrapolate && refreshes > 0
                                   ? static_cast<double>(ClampedRepeats(times)) / static_cast<double>(refreshes)
                                   : 0.0;
        if (std::getenv("FG_TEST_STATS")) {
            std::cerr << name << ": timeline " << timeline << ", clamp predicts " << clamped << " of " << refreshes
                      << " refreshes\n";
        }
        // A tenth of the frames go to a runtime holding every second refresh:
        // their refreshes may show a refresh off.
        Check(timeline > 0.8 - clamped, name + ": refreshes show their own time (" + std::to_string(timeline) +
                                            ", worst " + std::to_string(worst) + " periods, " +
                                            std::to_string(clamped) + " repeats the clamp predicts)");
        // ...and refreshes held back by the runtime show nothing new.
        Check(status.distinct_fps > 0.75 * status.output_fps,
              name + ": refreshes show new frames (" + std::to_string(status.distinct_fps) + " of " +
                  std::to_string(status.output_fps) + " fps)");
        presenter.Stop();
        Check(!runtime.ordering_violation && !g_release_violation, name + ": calls stayed ordered");
    }
}

// SteamVR with Pimax's driver, its GPU busy: now and then its compositor
// misses a refresh, and the wait it releases a refresh late reports twice
// the period, once. The game's frames were timed by that period: the next
// one ran five refreshes further ahead, and the four after it came a
// refresh apart instead of two while the lead came back (a stutter each
// time; seen every 0.3-0.5 s in a DCS flight on SteamVR 2.18). Timed on the
// refresh grid, the game's lead stays put.
void TestSteamVrMissedRefresh() {
    struct Case {
        FrameGenSynthesisMode mode;
        FrameGenMultiplier multiplier;
        const char* name;
    };
    for (const Case test : {Case{FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::k2, "extrapolate 2x"},
                            Case{FrameGenSynthesisMode::kInterpolate, FrameGenMultiplier::kDynamic, "interpolate dynamic"}}) {
        const std::string name = std::string("steamvr missed refresh, ") + test.name;
        FrameGenPresenter presenter;
        GpuLog gpu;
        Runtime runtime;
        runtime.paced = true;
        runtime.miss_reports_multiple = true;
        std::unique_ptr<App> owned;
        App* app = nullptr;
        StartJit(presenter, gpu, test.mode, test.multiplier, app, runtime, owned);
        app->eye_speed = 0.5;
        RunPipelined(*app, 900ms, 16ms, 26ms, {}, nullptr, 8ms);
        Check(presenter.Status().threaded && !presenter.Status().standby, name + ": engages");
        // About every 0.4 s, one of the runtime's waits misses a refresh.
        const FrameGenStatus engaged = presenter.Status();
        runtime.miss_every = 37;
        std::vector<XrDuration> leads;
        std::vector<std::uint32_t> told; // the presenter's lead as each frame ended
        RunPipelined(
            *app, 3000ms, 16ms, 26ms,
            [&](int, const XrFrameState& state) {
                const std::uint32_t lead_slots = presenter.Status().lead_slots;
                std::scoped_lock lock(g_xr_mutex);
                if (!runtime.submitted_times.empty()) {
                    leads.push_back(state.predictedDisplayTime - runtime.submitted_times.back());
                    told.push_back(lead_slots);
                }
            },
            nullptr, 8ms);
        const FrameGenStatus status = presenter.Status();
        Check(status.threaded && !status.standby && !status.runtime_halving,
              name + ": stays engaged, the misses too rare to be halving (" + status.dynamic_reason + ")");
        // Each frame's lead less the presenter's own lead's change: the lead
        // moving (a probe, or frames late in a hitch of the test's own
        // threads, which raises it a few refreshes for a while) is the
        // presenter's choice, not the period's timing this checks. Counted
        // as they were, 4-7 of about 120 frames went over in 2 of ~70 runs
        // here, each while the lead had risen (TestSteamVrMissedRefresh, Nov 2).
        std::vector<std::uint32_t> told_sorted = told;
        std::sort(told_sorted.begin(), told_sorted.end());
        const std::int64_t told_median = told_sorted.empty() ? 0 : told_sorted[told_sorted.size() / 2];
        std::vector<XrDuration> own(leads.size());
        for (std::size_t i = 0; i < leads.size(); ++i) {
            own[i] = leads[i] - (static_cast<std::int64_t>(told[i]) - told_median) * kPeriod;
        }
        std::vector<XrDuration> sorted = own;
        std::sort(sorted.begin(), sorted.end());
        const XrDuration median = sorted.empty() ? 0 : sorted[sorted.size() / 2];
        const auto ahead = std::count_if(own.begin(), own.end(),
                                         [&](XrDuration lead) { return lead > median + 2 * kPeriod; });
        // Timed by the reported period, 8-20% of the frames ran more than 2
        // refreshes past the median (up to 9); on the refresh grid none do.
        if (std::getenv("FG_TEST_STATS")) {
            std::cerr << name << ": lead " << engaged.lead_slots << " -> " << status.lead_slots << ", ups "
                      << status.lead_ups - engaged.lead_ups << ", downs " << status.lead_downs - engaged.lead_downs
                      << ", " << ahead << " frames over 2 refreshes past the median" << std::endl;
        }
        std::string sequence;
        for (std::size_t i = 0; i < leads.size(); ++i) {
            sequence += " " + std::to_string((leads[i] + kPeriod / 2) / kPeriod) + "/" + std::to_string(told[i]);
        }
        Check(!leads.empty() && ahead <= 2,
              name + ": the game's frames stay about as far ahead of the refreshes (" + std::to_string(ahead) + " of " +
                  std::to_string(leads.size()) + " over 2 refreshes past the median of " +
                  std::to_string(static_cast<double>(median) / kPeriod) + "; lead " +
                  std::to_string(status.lead_slots) + ", ups " + std::to_string(status.lead_ups) + ", downs " +
                  std::to_string(status.lead_downs) + "; leads in refreshes:" + sequence + ")");
        Check(status.distinct_fps > 0.8 * status.output_fps,
              name + ": refreshes show new frames (" + std::to_string(status.distinct_fps) + " of " +
                  std::to_string(status.output_fps) + " fps)");
        presenter.Stop();
        Check(!runtime.ordering_violation && !g_release_violation, name + ": calls stayed ordered");
    }
}

// What the OSD and the app say while the runtime halves the frame rate:
// engaged and standing by, the line under the row says so and the app's
// line ends with it; other states keep their own reasons.
void TestOsdRuntimeHalving() {
    const std::string arrow = " \xE2\x86\x92 ";
    const std::string dot = " \xC2\xB7 ";
    std::vector<FrameGenOsdText> said;
    FrameGenStatus status;
    status.state = FrameGenState::kActive;
    status.mode = FrameGenSynthesisMode::kExtrapolate;
    status.dynamic = true;
    status.app_fps = 45.0;
    status.distinct_fps = 45.0;
    status.gpu_ms = 1.2;
    status.runtime_halving = true;
    said.push_back(DescribeFrameGen(status, true));
    FrameGenOsdText text = said.back();
    Check(text.row == "On  /  Extrapolate  /  Dynamic" && text.detail == kHalvingDetail &&
              text.compact == "Dynamic  /  45" + arrow + "45 fps" && text.badge == "ON" && text.state == "active",
          "halving engaged: " + text.row + " | " + text.detail + " | " + text.compact);
    Check(text.reason == "Extrapolate" + dot + "Dynamic" + dot + "45" + arrow + "45 fps" + dot + "GPU 1.2 ms" + dot +
                             kHalvingReason,
          "halving engaged: the app's line " + text.reason);
    status.standby = status.full_rate = true;
    said.push_back(DescribeFrameGen(status, true));
    text = said.back();
    // Standing by for it, the compact line says why, not the game's rate.
    Check(text.row == "Standby  /  Dynamic" && text.detail == kHalvingDetail &&
              text.compact == "Standby  /  runtime at half rate" && text.badge == "STBY" && text.state == "standby" &&
              text.reason == "Dynamic" + dot + "game at 45 fps" + dot + kHalvingReason,
          "halving standing by: " + text.row + " | " + text.detail + " | " + text.compact + " | " + text.reason);
    // Its runtime known, the setting to turn off; Dynamic's retry counted down.
    status.runtime_name = "Pimax OpenXR";
    status.halving_retry_s = 39.2;
    said.push_back(DescribeFrameGen(status, true));
    text = said.back();
    Check(text.row == "Standby  /  Dynamic  /  retrying in 40 s" &&
              text.detail == "Runtime at half rate: turn off Smart Smoothing in Pimax Play" &&
              text.compact == "Standby  /  runtime at half rate" &&
              text.reason == "Dynamic" + dot + "game at 45 fps" + dot +
                                 "the runtime holds frames to half rate: turn off Smart Smoothing in Pimax Play",
          "halving standing by, Pimax: " + text.row + " | " + text.detail + " | " + text.reason);
    for (const auto& [runtime, remedy] : std::vector<std::pair<std::string, std::string>>{
             {"PimaxXR (Unofficial)", "turn off Smart Smoothing in Pimax Play"},
             {"SteamVR/OpenXR", "turn off Motion Smoothing in SteamVR"},
             {"VirtualDesktop", "turn off SSW in Virtual Desktop"},
             {"Oculus", "turn off ASW"},
             {"Varjo OpenXR Runtime", ""}}) {
        Check(FrameGenHalvingRemedy(runtime) == remedy, "halving remedy for " + runtime);
    }
    status.runtime_name.clear();
    status.halving_retry_s = 0.0;
    status.runtime_halving = false;
    Check(DescribeFrameGen(status, true).detail == "The game runs at 45 fps" &&
              DescribeFrameGen(status, true).compact == "Standby  /  game at 45 fps",
          "not halving: standing by as before");
    status.runtime_halving = true;
    status.state = FrameGenState::kPaused;
    status.reason = "runtime rejected a generated frame (-2)";
    said.push_back(DescribeFrameGen(status, true));
    Check(said.back().detail == "Runtime rejected a generated frame (-2)" &&
              said.back().reason.find(kHalvingReason) == std::string::npos,
          "halving paused: the pause's own reason (" + said.back().detail + ")");
    status.state = FrameGenState::kOff;
    said.push_back(DescribeFrameGen(status, true));
    Check(said.back().detail.empty() && said.back().reason.empty(), "halving off: nothing to say");
    for (const FrameGenOsdText& words : said) {
        for (const std::string& line : {words.row, words.compact, words.detail, words.reason}) {
            for (const char* jargon : {"cockpit", "Direct3D", "Vulkan", "quad", "MSFS", "DCS", "full rate", "->"}) {
                Check(line.find(jargon) == std::string::npos, "plain words: \"" + line + "\" says " + jargon);
            }
        }
    }
}

// Composition metadata is application-owned only until xrEndFrame returns.
// Poison its storage between frames: copied/repeated/generated submissions
// must use owned values, while inline submissions may use the live chain.
void TestCompositionExtensions() {
    for (const auto mode : {FrameGenSynthesisMode::kInterpolate, FrameGenSynthesisMode::kExtrapolate}) {
        for (int path = 0; path < 3; ++path) {
            const std::string name = "composition metadata path " + std::to_string(path) + " " + ToString(mode);
            FrameGenPresenter presenter;
            GpuLog gpu;
            gpu.threaded = path > 0;
            gpu.jit = path == 2;
            Runtime runtime;
            runtime.paced = true;
            StartPresenter(presenter, gpu, mode);
            App app(presenter, runtime);
            XrCompositionLayerColorScaleBiasKHR color{}, reverse_color{};
            XrCompositionLayerAlphaBlendFB blend{}, reverse_blend{};
            const auto restore = [&] {
                color = {XR_TYPE_COMPOSITION_LAYER_COLOR_SCALE_BIAS_KHR};
                color.colorScale = {0.25f, 0.5f, 0.75f, 1.0f};
                color.colorBias = {0.1f, 0.2f, 0.3f, 0.0f};
                blend = {XR_TYPE_COMPOSITION_LAYER_ALPHA_BLEND_FB};
                blend.srcFactorColor = XR_BLEND_FACTOR_SRC_ALPHA_FB;
                blend.dstFactorColor = XR_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA_FB;
                blend.srcFactorAlpha = XR_BLEND_FACTOR_ONE_FB;
                blend.dstFactorAlpha = XR_BLEND_FACTOR_ZERO_FB;
                reverse_color = color;
                reverse_blend = blend;
                color.next = &blend;
                reverse_blend.next = &reverse_color;
            };
            restore();
            app.projection.next = &color;
            app.quad.next = &reverse_blend;
            XrCompositionLayerCylinderKHR cylinder{XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR};
            XrCompositionLayerEquirectKHR equirect{XR_TYPE_COMPOSITION_LAYER_EQUIRECT_KHR};
            XrCompositionLayerEquirect2KHR equirect2{XR_TYPE_COMPOSITION_LAYER_EQUIRECT2_KHR};
            XrCompositionLayerCubeKHR cube{XR_TYPE_COMPOSITION_LAYER_CUBE_KHR};
            cylinder.next = equirect.next = equirect2.next = cube.next = &reverse_blend;
            for (const void* layer : {static_cast<const void*>(&app.quad), static_cast<const void*>(&cylinder),
                                      static_cast<const void*>(&equirect), static_cast<const void*>(&equirect2),
                                      static_cast<const void*>(&cube)}) {
                app.layers.push_back(reinterpret_cast<const XrCompositionLayerBaseHeader*>(layer));
            }
            std::atomic<int> checked{0}, generated{0};
            const auto submit = app.calls.submit;
            app.calls.submit = [&](XrSession session, const XrFrameEndInfo* info) {
                if (info->layerCount) {
                    Check(info->layerCount == app.layers.size(), name + ": all layers kept");
                    for (std::uint32_t i = 0; i < info->layerCount; ++i) {
                        const auto* first = static_cast<const XrBaseInStructure*>(info->layers[i]->next);
                        Check(first && first->type == (i == 0 ? XR_TYPE_COMPOSITION_LAYER_COLOR_SCALE_BIAS_KHR
                                                             : XR_TYPE_COMPOSITION_LAYER_ALPHA_BLEND_FB),
                              name + ": chain starts in application order");
                        const auto* second = first->next;
                        Check(second && second->next == nullptr, name + ": both nodes kept, chain terminated");
                        const auto* colors = reinterpret_cast<const XrCompositionLayerColorScaleBiasKHR*>(i == 0 ? first : second);
                        const auto* blends = reinterpret_cast<const XrCompositionLayerAlphaBlendFB*>(i == 0 ? second : first);
                        Check(colors->type == XR_TYPE_COMPOSITION_LAYER_COLOR_SCALE_BIAS_KHR &&
                                  colors->colorScale.r == 0.25f && colors->colorScale.g == 0.5f &&
                                  colors->colorScale.b == 0.75f && colors->colorScale.a == 1.0f &&
                                  colors->colorBias.r == 0.1f && colors->colorBias.g == 0.2f &&
                                  colors->colorBias.b == 0.3f && colors->colorBias.a == 0.0f,
                              name + ": color values survive application storage reuse");
                        Check(blends->type == XR_TYPE_COMPOSITION_LAYER_ALPHA_BLEND_FB &&
                                  blends->srcFactorColor == XR_BLEND_FACTOR_SRC_ALPHA_FB &&
                                  blends->dstFactorColor == XR_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA_FB &&
                                  blends->srcFactorAlpha == XR_BLEND_FACTOR_ONE_FB &&
                                  blends->dstFactorAlpha == XR_BLEND_FACTOR_ZERO_FB,
                              name + ": alpha factors survive application storage reuse");
                    }
                    const auto* projection = reinterpret_cast<const XrCompositionLayerProjection*>(info->layers[0]);
                    if (projection->views[0].subImage.swapchain != kLeft) ++generated;
                    ++checked;
                }
                return submit(session, info);
            };
            for (int i = 0; i < 12; ++i) {
                const auto frame = app.Wait();
                restore();
                app.Begin();
                app.Release();
                Check(XR_SUCCEEDED(app.End(frame.predictedDisplayTime)), name + ": end");
                color.type = blend.type = reverse_color.type = reverse_blend.type = XR_TYPE_UNKNOWN;
            }
            if (path > 0) std::this_thread::sleep_for(60ms);
            const auto status = presenter.Status();
            presenter.Stop();
            Check(checked > 12 && generated > 0 && status.state == FrameGenState::kActive &&
                      status.threaded == (path > 0), name + ": every presentation path exercised");
            Check(!runtime.ordering_violation && !g_release_violation, name + ": calls stayed ordered");
        }
    }
}

// Unsupported frame/layer/view extension semantics use the original frame
// once, then pass through for this session. A live JIT rejection must get a
// runtime slot before returning; it may never keep the application's chain.
void TestCompositionUnsupportedChains() {
    for (int path = 0; path < 3; ++path) {
        for (int kind = 0; kind < 3; ++kind) {
            for (const bool live : {false, true}) {
                const std::string name = "unsupported composition " + std::to_string(path) + "/" +
                                         std::to_string(kind) + (live ? " live" : " startup");
                FrameGenPresenter presenter;
                GpuLog gpu;
                gpu.threaded = path > 0;
                gpu.jit = path == 2;
                Runtime runtime;
                runtime.paced = true;
                StartPresenter(presenter, gpu, FrameGenSynthesisMode::kExtrapolate);
                App app(presenter, runtime);
                if (live) {
                    for (int i = 0; i < 10; ++i) app.Frame();
                    Check(presenter.Status().state == FrameGenState::kActive, name + ": engaged first");
                }
                const auto before = presenter.Status();
                XrSecondaryViewConfigurationFrameEndInfoMSFT secondary{XR_TYPE_SECONDARY_VIEW_CONFIGURATION_FRAME_END_INFO_MSFT};
                XrCompositionLayerDepthTestFB depth_test{XR_TYPE_COMPOSITION_LAYER_DEPTH_TEST_FB};
                XrCompositionLayerSpaceWarpInfoFB space_warp{XR_TYPE_COMPOSITION_LAYER_SPACE_WARP_INFO_FB};
                const void* expected = kind == 0 ? static_cast<const void*>(&secondary)
                                               : kind == 1 ? static_cast<const void*>(&depth_test)
                                                           : static_cast<const void*>(&space_warp);
                std::atomic<int> originals{0};
                const auto submit = app.calls.submit;
                app.calls.submit = [&](XrSession session, const XrFrameEndInfo* info) {
                    if (info->layerCount) {
                        const auto* projection = reinterpret_cast<const XrCompositionLayerProjection*>(info->layers[0]);
                        const void* chain = kind == 0 ? info->next : kind == 1 ? projection->next : projection->views[0].next;
                        if (chain == expected) ++originals;
                    }
                    return submit(session, info);
                };
                if (kind == 0) app.end_next = expected;
                if (kind == 1) app.projection.next = expected;
                if (kind == 2) app.views[0].next = expected;
                app.Frame();
                Check(originals == 1, name + ": first unsupported frame reaches its runtime slot intact");
                for (int i = 0; i < 6; ++i) app.Frame();
                const auto after = presenter.Status();
                Check(after.state == FrameGenState::kUnavailable && !after.threaded && presenter.OwnsPacing() &&
                          after.reason.find("extension type") != std::string::npos &&
                          after.demoted == before.demoted && after.failures == before.failures && originals == 7,
                      name + ": original frames keep flowing with a stable, named compatibility refusal");
                presenter.Stop();
                Check(!runtime.ordering_violation && !g_release_violation, name + ": calls stayed ordered");
            }
        }
    }
}

void TestCompositionRefusalSurvivesRuntimeFailure() {
    for (int path = 0; path < 3; ++path) {
        FrameGenPresenter presenter;
        GpuLog gpu;
        gpu.threaded = path > 0;
        gpu.jit = path == 2;
        Runtime runtime;
        runtime.paced = true;
        StartPresenter(presenter, gpu, FrameGenSynthesisMode::kExtrapolate);
        App app(presenter, runtime);
        for (int i = 0; i < 10; ++i) app.Frame();
        XrCompositionLayerDepthTestFB depth_test{XR_TYPE_COMPOSITION_LAYER_DEPTH_TEST_FB};
        app.projection.next = &depth_test;
        std::atomic<bool> reject{true};
        const auto submit = app.calls.submit;
        app.calls.submit = [&](XrSession session, const XrFrameEndInfo* info) {
            if (info->layerCount && info->layers[0]->next == &depth_test && reject.exchange(false)) {
                runtime.fail_next_submit = true;
            }
            return submit(session, info);
        };
        // Replace the callbacks a running presenter copied at its start:
        // it hands this unsupported frame to the application's own end.
        const auto frame = app.Wait();
        app.Begin();
        app.Release();
        Check(app.End(frame.predictedDisplayTime) == XR_ERROR_TIME_INVALID && !reject,
              "composition refusal: its original submission failure reaches the app");
        app.projection.next = nullptr;
        presenter.Toggle();
        presenter.Toggle();
        presenter.SetConfigured(false);
        presenter.SetConfigured(true);
        FrameGenResolvedSettings settings;
        settings.enabled = true;
        settings.synthesis_mode = FrameGenSynthesisMode::kExtrapolate;
        settings.multiplier = FrameGenMultiplier::k2;
        presenter.Configure(settings);
        for (int i = 0; i < 8; ++i) app.Frame();
        const auto refused = presenter.Status();
        Check(refused.state == FrameGenState::kUnavailable && !refused.threaded && !refused.retry_pending &&
                  refused.reason.find("extension type") != std::string::npos && presenter.OwnsPacing(),
              "composition refusal: submission failures, toggles and settings never re-arm generation");
        presenter.Stop();
        StartPresenter(presenter, gpu, FrameGenSynthesisMode::kExtrapolate);
        for (int i = 0; i < 8; ++i) app.Frame();
        const auto restarted = presenter.Status();
        presenter.Stop();
        Check(restarted.state == FrameGenState::kActive && restarted.threaded == (path > 0),
              "composition refusal: a new session can generate again without the unsupported metadata");
        Check(!runtime.ordering_violation && !g_release_violation, "composition refusal: calls stayed ordered");
    }
}

void TestCompositionQuadUnsupportedChains() {
    for (const bool after_claim : {false, true}) {
        FrameGenPresenter presenter;
        GpuLog gpu;
        Runtime runtime;
        runtime.paced = true;
        StartQuad(presenter, gpu, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::k2);
        QuadApp app(presenter, runtime);
        for (int i = 0; i < 3; ++i) app.Frame();
        app.Run(300ms);
        Check(presenter.Status().quad && presenter.Status().threaded, "unsupported quad: composing first");
        XrCompositionLayerDepthTestFB depth_test{XR_TYPE_COMPOSITION_LAYER_DEPTH_TEST_FB};
        XrSecondaryViewConfigurationFrameEndInfoMSFT secondary{XR_TYPE_SECONDARY_VIEW_CONFIGURATION_FRAME_END_INFO_MSFT};
        bool claimed = false;
        if (after_claim) {
            app.after_claim = [&](FrameGenQuadRoute route) {
                if (route == FrameGenQuadRoute::kClaimed) {
                    claimed = true;
                    app.end_next = &secondary;
                }
                return true;
            };
        } else {
            app.projection_next = &depth_test;
        }
        app.Frame();
        Check(after_claim ? claimed : app.ended.back().route != FrameGenQuadRoute::kClaimed,
              "unsupported quad: source chains are refused before claim, late chains identified after it");
        app.after_claim = {};
        app.end_next = nullptr;
        for (int i = 0; i < 6; ++i) app.Frame();
        const auto status = presenter.Status();
        presenter.Stop();
        Check(status.state == FrameGenState::kUnavailable && !status.threaded && runtime.not_stereo == 0 &&
                  !runtime.ordering_violation && !g_release_violation,
              "unsupported quad: following frames pass through composed, four raw views never reach stereo");
    }
}

} // namespace

// FG_TEST_ONLY=<name> runs only the tests whose name contains it. Each test
// is named on stderr as it starts, so a failure, a hang or a CTest timeout
// says which one it was in (the policy tests' process too).
// What the OSD and the app say about each status: short, general words in
// one vocabulary (On, Standby, Starting, Paused, Unavailable, Off).
void TestOsdDescription() {
    const std::string arrow = " \xE2\x86\x92 ";
    const std::string dot = " \xC2\xB7 ";
    std::vector<FrameGenOsdText> said;
    const auto describe = [&](const FrameGenStatus& status, bool started = true) {
        said.push_back(DescribeFrameGen(status, started));
        return said.back();
    };
    FrameGenStatus status;
    status.state = FrameGenState::kActive;
    status.dynamic = true;
    status.multiplier = 2;
    status.app_fps = 45.2;
    status.distinct_fps = 89.6;
    status.gpu_ms = 3.14;
    FrameGenOsdText text = describe(status);
    Check(text.row == "On  /  Interpolate  /  Dynamic" && text.detail == "45" + arrow + "90 fps  /  GPU 3.1 ms",
          "generating: row " + text.row + " | " + text.detail);
    Check(text.compact == "Dynamic  /  45" + arrow + "90 fps", "generating: compact " + text.compact);
    Check(text.badge == "ON" && text.shown_fps == 89.6 && text.state == "active", "generating: the FPS badge");
    Check(text.reason == "Interpolate" + dot + "Dynamic" + dot + "45" + arrow + "90 fps" + dot + "GPU 3.1 ms",
          "generating: the app's line " + text.reason);
    Check(!text.uses_depth && !text.uses_motion_vectors, "generating without the game's data: no note");
    // Depth is noted only once it is in use, not while sent or checked.
    for (const FrameGenDepthState sent : {FrameGenDepthState::kNotSent, FrameGenDepthState::kChecking,
                                          FrameGenDepthState::kEmpty, FrameGenDepthState::kUnusable}) {
        status.depth = sent;
        Check(!describe(status).uses_depth, "depth sent but not in use: no note");
    }
    status.depth = FrameGenDepthState::kInUse;
    status.motion_vectors = true;
    text = describe(status);
    Check(text.uses_depth && text.uses_motion_vectors && text.detail == "45" + arrow + "90 fps  /  GPU 3.1 ms",
          "generating with depth and motion vectors: noted apart from the detail text");
    status.full_rate = true;
    Check(!describe(status).uses_depth, "standing by: frames pass through, so no note");
    status.full_rate = false;
    status.depth = FrameGenDepthState::kUnknown;
    status.motion_vectors = false;

    status.dynamic = false;
    status.multiplier = 3;
    status.mode = FrameGenSynthesisMode::kExtrapolate;
    status.gpu_ms = -1.0;
    status.app_fps = 30.0;
    status.distinct_fps = 90.0;
    text = describe(status);
    Check(text.row == "On  /  Extrapolate  /  3x" && text.detail == "30" + arrow + "90 fps", "fixed: " + text.row + " | " + text.detail);
    status.automatic = true;
    text = describe(status);
    Check(text.row == "On  /  Extrapolate  /  Auto 3x" && text.compact == "Auto 3x  /  30" + arrow + "90 fps" &&
              text.shown_fps == 90.0,
          "auto: " + text.row + " | " + text.compact);

    status.full_rate = true;
    status.app_fps = 89.7;
    text = describe(status);
    Check(text.row == "Standby  /  Auto" && text.detail == "The game runs at 90 fps" &&
              text.compact == "Standby  /  game at 90 fps" && text.badge == "STBY" && text.shown_fps == 0.0 &&
              text.state == "standby" && text.reason == "Auto" + dot + "game at 90 fps",
          "auto at full rate stands by: " + text.row + " | " + text.reason);
    status.dynamic = true;
    status.standby = true;
    status.automatic = false;
    status.app_fps = 84.0;
    text = describe(status);
    Check(text.row == "Standby  /  Dynamic" && text.detail == "The game runs at 84 fps" && text.badge == "STBY" &&
              text.state == "standby",
          "dynamic stands by: " + text.row);
    // The runtime's display times do not advance with the time (Varjo's after
    // a loading stall): standing by and starting say they wait for that.
    status.runtime_clock_displaced = true;
    text = describe(status);
    Check(text.row == "Standby  /  Dynamic" && text.detail == "Waiting for the runtime's frame timing to recover" &&
              text.reason == "Dynamic" + dot + "game at 84 fps" + dot + "waiting for the runtime's frame timing to recover",
          "dynamic stands by for the runtime's clock: " + text.detail + " | " + text.reason);
    {
        FrameGenStatus starting;
        starting.state = FrameGenState::kWaiting;
        starting.runtime_clock_displaced = true;
        starting.reason = "the runtime's display times ran 2.4 s ahead of the time that passed";
        const FrameGenOsdText waiting = describe(starting);
        Check(waiting.row == "Starting" && waiting.badge == "WAIT" &&
                  waiting.detail == "Waiting for the runtime's frame timing to recover" &&
                  waiting.reason == "waiting for the runtime's frame timing to recover",
              "starting waits for the runtime's clock: " + waiting.detail + " | " + waiting.reason);
    }
    status.runtime_clock_displaced = false;
    status.quad_declining = true;
    status.reason = "the layer composes the quad views for a while";
    text = describe(status);
    Check(text.row == "Standby" && text.badge == "STBY" && text.state == "standby" &&
              text.detail.find("retrying soon") != std::string::npos &&
              text.reason.find("could not be shown") != std::string::npos &&
              text.reason.find("quad") == std::string::npos,
          "frames that could not be written stand by: " + text.row + " | " + text.reason);

    status = FrameGenStatus{};
    status.state = FrameGenState::kWaiting;
    text = describe(status);
    Check(text.row == "Starting" && text.detail == "Waiting for steady frames" && text.compact == "Starting" &&
              text.badge == "WAIT" && text.state == "waiting" && text.reason.empty(),
          "waiting: " + text.row);
    status.state = FrameGenState::kPaused;
    status.reason = "runtime rejected a generated frame (-2)";
    status.retry_pending = true;
    text = describe(status);
    Check(text.row == "Paused  /  retrying soon" && text.detail == "Runtime rejected a generated frame (-2)" &&
              text.compact == "Paused" && text.badge == "PAUSED" && text.state == "paused" &&
              text.reason == "runtime rejected a generated frame (-2)" + dot + "retrying soon",
          "paused: " + text.row + " | " + text.reason);
    status.retry_pending = false;
    Check(describe(status).reason == "runtime rejected a generated frame (-2)", "paused for good: the reason alone");
    status.state = FrameGenState::kUnavailable;
    status.reason = "no backend for this API";
    text = describe(status);
    Check(text.row == "Unavailable" && text.detail == "No backend for this API" && text.compact == "Unavailable" &&
              text.badge == "N/A" && text.state == "unavailable" && text.reason == "no backend for this API",
          "unavailable: " + text.row);
    status = FrameGenStatus{};
    text = describe(status);
    Check(text.row == "Off" && text.compact == "Off" && text.detail.empty() && text.badge == "OFF" && text.state == "off" &&
              text.reason.empty(),
          "off: " + text.row);
    text = describe(status, false);
    Check(text.row == "Disabled" && text.badge.empty(), "never started: " + text.row);

    for (const FrameGenOsdText& words : said) {
        for (const std::string& line : {words.row, words.compact, words.detail, words.reason}) {
            for (const char* jargon : {"cockpit", "Direct3D", "Vulkan", "quad", "MSFS", "DCS", "full rate", "->"}) {
                Check(line.find(jargon) == std::string::npos, "plain words: \"" + line + "\" says " + jargon);
            }
        }
    }
}

// --- The lead's ceiling from the history ring ----------------------------------------

// The fake's history ring (FakeGpu::Capture) takes a slot at the capture on
// the CPU, as the game releases its views; capture_lag only delays the
// capture's GPU completion. In a ring of five a moved real frame keeps its
// previous images until the fourth newer frame is captured: at 2x, 8
// refreshes and the game's work after that frame's release. Its last moved
// refresh at a lead of L is written right after refresh L + 1, so a game
// working 5.5 ms after each wait holds a lead of 7 (half a refresh inside)
// and not 8 (half a refresh past); at 3x (12 refreshes, two moved ones) 10
// and not 11.

// The lead the ring holds whatever the game's capture timing
// (FrameGenRingLeadFloor): the ring's slots less two cadences extrapolating,
// less one interpolating; a ring of three or less holds 1 (a refresh at a
// time).
void TestRingLeadFloor() {
    Check(FrameGenRingLeadFloor(5, false, 2) == 6 && FrameGenRingLeadFloor(5, false, 3) == 9 &&
              FrameGenRingLeadFloor(5, false, 4) == 12,
          "ring lead floor: a ring of five extrapolating holds three cadences");
    Check(FrameGenRingLeadFloor(5, true, 2) == 8, "ring lead floor: interpolating, four cadences");
    Check(FrameGenRingLeadFloor(5, false, 1) == 3 && FrameGenRingLeadFloor(5, true, 1) == 4,
          "ring lead floor: Dynamic's cadence of a refresh");
    Check(FrameGenRingLeadFloor(3, false, 2) == 2, "ring lead floor: a ring of three");
}

// Moved frames written so far (composed ones too): extrapolated past their
// real frame, or interpolated short of it.
int MovedWrites(GpuLog& gpu) {
    return SynthesesWhere(gpu, [](FrameGenSynthesisMode mode, float fraction) {
        return mode == FrameGenSynthesisMode::kExtrapolate ? fraction > 0.0f : fraction < 1.0f;
    });
}

// A game against a paced runtime at 90 Hz, presented just in time: its
// canvas (App, with depth), or quad views Frame Generation composes
// (QuadApp).
struct CeilingGame {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    std::unique_ptr<App> owned;
    App* app{nullptr};
    std::unique_ptr<QuadApp> quad;

    CeilingGame(bool quad_views, FrameGenSynthesisMode mode, FrameGenMultiplier multiplier, Logger* logger = nullptr) {
        runtime.paced = true;
        if (quad_views) {
            StartQuad(presenter, gpu, mode, multiplier);
            quad = std::make_unique<QuadApp>(presenter, runtime);
        } else {
            StartJit(presenter, gpu, mode, multiplier, app, runtime, owned, logger);
        }
    }
    ~CeilingGame() { presenter.Stop(); }
    CeilingGame(const CeilingGame&) = delete;
    CeilingGame& operator=(const CeilingGame&) = delete;

    void Frames(int count) {
        for (int i = 0; i < count; ++i) {
            if (quad) {
                quad->Frame();
            } else {
                app->Frame();
            }
        }
    }
    // Frames working works[i % size] each, until `until` (when given).
    void Run(std::chrono::milliseconds duration, const std::vector<std::chrono::microseconds>& works,
             const std::function<bool()>& until = {}) {
        if (quad) {
            quad->RunWorks(duration, works, until);
        } else {
            RunWork(*app, duration, works, [&](const XrFrameState&) { return until && until(); });
        }
    }
    bool Ordered() const { return !runtime.ordering_violation && !g_release_violation; }
};

// What a stretch of a CeilingGame's run did.
struct CeilingWindow {
    FrameGenStatus before;
    FrameGenStatus after;
    int refreshes{0}; // submissions
    int moved{0};     // moved frames written

    std::uint64_t Exhausted() const { return after.ring_exhausted - before.ring_exhausted; }
    std::uint64_t Short() const { return after.ring_short - before.ring_short; }
    std::string Text() const {
        return "lead " + std::to_string(after.lead_slots) + ", ceiling " + std::to_string(after.lead_ceiling) +
               ", ring moves -" + std::to_string(after.lead_ring_downs) + "/+" + std::to_string(after.lead_ring_raises) +
               ", " + std::to_string(Exhausted()) + " found their images replaced (" + std::to_string(Short()) +
               " a capture short, " + std::to_string(after.ring_short_ignored - before.ring_short_ignored) +
               " of those ignored), " + std::to_string(moved) + " moved, of " + std::to_string(refreshes) +
               " refreshes" +
               (std::getenv("FG_TEST_STATS")
                    ? "; generated +" + std::to_string(after.generated - before.generated) + ", unmeasured +" +
                          std::to_string(after.unmeasured_copies - before.unmeasured_copies) + ", skipped +" +
                          std::to_string(after.copies_skipped - before.copies_skipped) + ", unready +" +
                          std::to_string(after.unready_capture - before.unready_capture) + ", unwritten +" +
                          std::to_string(after.unwritten - before.unwritten) + ", app frames +" +
                          std::to_string(after.app_frames - before.app_frames) + ", multiplier " +
                          std::to_string(after.multiplier) + ", refreshes per real frame " +
                          std::to_string(after.refreshes_per_real_frame)
                    : std::string());
    }
};

CeilingWindow MeasureCeiling(CeilingGame& game, std::chrono::milliseconds duration,
                             const std::vector<std::chrono::microseconds>& works) {
    CeilingWindow window;
    window.before = game.presenter.Status();
    const std::size_t first = game.runtime.Submissions();
    const int moved = MovedWrites(game.gpu);
    game.Run(duration, works);
    window.after = game.presenter.Status();
    window.refreshes = static_cast<int>(game.runtime.Submissions() - first);
    window.moved = MovedWrites(game.gpu) - moved;
    return window;
}

FrameGenLeadPolicy PinnedLead(std::uint32_t lead, bool ring_ceiling) {
    FrameGenLeadPolicy policy;
    policy.pinned_lead = lead;
    policy.ring_ceiling = ring_ceiling;
    return policy;
}

// DCS on Virtual Desktop (Pierpaolo, 2026-10-20): at a lead of 8, 198
// refreshes in 30 s found their real frame's images replaced in the history
// ring, its moved refreshes shown as exact copies. A lead the ring is a
// capture short for: two real frames finding their previous images replaced
// lower the lead's ceiling a refresh, and the lead with it, until the ring
// holds it. Off, the lead stays and half the refreshes stand still. Canvas
// and quad views at 2x, and the canvas at 3x (12, two refreshes above what
// the ring holds: lowered twice).
void TestLeadCeilingFollowsRing() {
    struct Variant {
        const char* name;
        bool quad;
        FrameGenMultiplier multiplier;
        std::uint32_t pinned;
        std::uint32_t holds; // the lead the ring holds
        std::uint64_t downs;
    };
    for (const Variant& variant : {Variant{"ring ceiling 2x", false, FrameGenMultiplier::k2, 8, 7, 1},
                                   Variant{"ring ceiling 3x", false, FrameGenMultiplier::k3, 12, 10, 2},
                                   Variant{"ring ceiling quad 2x", true, FrameGenMultiplier::k2, 8, 7, 1}}) {
        for (const bool on : {false, true}) {
            const std::string name = std::string(variant.name) + (on ? "" : " (off)");
            CeilingGame game(variant.quad, FrameGenSynthesisMode::kExtrapolate, variant.multiplier);
            game.presenter.SetLeadPolicy(PinnedLead(variant.pinned, on));
            game.Frames(3);
            game.Run(1000ms, {5500us});
            const CeilingWindow window = MeasureCeiling(game, 1000ms, {5500us});
            const FrameGenStatus& status = window.after;
            std::cerr << "  " << name << ": " << window.Text() << std::endl;
            Check(game.Ordered(), name + ": calls stayed ordered");
            if (!on) {
                Check(status.lead_slots == variant.pinned && status.lead_ceiling == 0,
                      name + ": the lead stays where it was pinned (" + window.Text() + ")");
                Check(window.Exhausted() > static_cast<std::uint64_t>(window.refreshes / 4),
                      name + ": its moved refreshes find their frame's images replaced (" + window.Text() + ")");
                Check(window.Short() * 10 >= window.Exhausted() * 9,
                      name + ": ...a capture short, their newest images kept (" + window.Text() + ")");
                Check(!status.lead_ceiling_on, name + ": Status says the ceiling is off");
                continue;
            }
            Check(status.lead_ceiling == variant.holds && status.lead_slots == variant.holds,
                  name + ": the lead comes down to what the ring holds (" + window.Text() + ")");
            Check(status.lead_ring_downs == variant.downs && status.lead_ring_raises == 0,
                  name + ": a refresh at a time, " + std::to_string(variant.downs) + " (" + window.Text() + ")");
            Check(window.Exhausted() <= static_cast<std::uint64_t>(window.refreshes / 50) &&
                      window.moved > window.refreshes / 4,
                  name + ": its refreshes move their frame again (" + window.Text() + ")");
            Check(game.gpu.ring_refusals == 0 && status.quad_write_declines == 0,
                  name + ": nothing is asked of the backend it no longer has");
            Check(status.lead_ceiling_on, name + ": Status says the ceiling is on");
        }
    }
}

// Dynamic at the game's own rate (quad views, the backend's ring of five),
// the game's work one, then two, then two refreshes less 3 ms: released at
// once when it asks late, its real frames come 1.45 refreshes apart, and
// only the refreshes in the longer gaps are moved. The ring holds a lead of
// 6 for them. Pinned at 8, the ceiling comes down twice, keyed by Dynamic's
// typical refreshes per real frame (2; its floor is 3); off, those
// refreshes stand still. (A game a real frame every 1.13 refreshes, work of
// one, one, then two refreshes, keeps its five newest frames for under six
// refreshes: at a lead of 7 a frame is no longer kept by its last refresh,
// nothing is moved, and nothing finds the ring short.)
void TestLeadCeilingDynamicFollowsSpacing() {
    for (const bool on : {true, false}) {
        const std::string name = std::string("ring ceiling, Dynamic") + (on ? "" : " (off)");
        CeilingGame game(true, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::kDynamic);
        game.presenter.SetDynamicPolicy(GuardDynamic());
        game.presenter.SetLeadPolicy(PinnedLead(8, on));
        const auto works = QuadTicks(game.runtime, {1, 2, 2});
        auto composing = [&] {
            const FrameGenStatus status = game.presenter.Status();
            return status.threaded && status.quad && !status.standby;
        };
        game.Run(3000ms, works, composing);
        Check(composing(), name + ": composing under Dynamic");
        game.Run(1500ms, works);
        const CeilingWindow window = MeasureCeiling(game, 1000ms, works);
        const FrameGenStatus& status = window.after;
        std::cerr << "  " << name << ": " << window.Text() << std::endl;
        Check(game.Ordered() && composing(), name + ": calls stayed ordered, still composing");
        if (on) {
            Check(status.lead_ceiling == 6 && status.lead_slots == 6 && status.lead_ring_downs == 2,
                  name + ": the ceiling comes down to what the ring holds (" + window.Text() + ")");
            Check(window.Exhausted() <= static_cast<std::uint64_t>(window.refreshes / 50) &&
                      window.moved > window.refreshes / 6,
                  name + ": its refreshes move their frame again (" + window.Text() + ")");
        } else {
            Check(window.Exhausted() > static_cast<std::uint64_t>(window.refreshes / 10),
                  name + ": its moved refreshes find their frame's images replaced (" + window.Text() + ")");
        }
    }
}

// Dynamic's floor is the ring's at a refresh per real frame (3), not at its
// typical 2 refreshes per real frame (6): a game a real frame every 1.13
// refreshes (work of one, one, then two refreshes) pinned at 6 finds the
// ring short there, and the ceiling comes down to 5. With the fixed 2x floor
// it would be held at 6.
void TestLeadCeilingDynamicFloor() {
    const std::string name = "ring ceiling, Dynamic's floor";
    CeilingGame game(true, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::kDynamic);
    game.presenter.SetDynamicPolicy(GuardDynamic());
    game.presenter.SetLeadPolicy(PinnedLead(6, true));
    const auto works = QuadTicks(game.runtime, {1, 1, 2});
    auto composing = [&] {
        const FrameGenStatus status = game.presenter.Status();
        return status.threaded && status.quad && !status.standby;
    };
    game.Run(3000ms, works, composing);
    Check(composing(), name + ": composing under Dynamic");
    game.Run(1500ms, works);
    const CeilingWindow window = MeasureCeiling(game, 1000ms, works);
    const FrameGenStatus& status = window.after;
    std::cerr << "  " << name << ": " << window.Text() << ", held " << status.lead_ring_held << std::endl;
    Check(game.Ordered() && composing(), name + ": calls stayed ordered, still composing");
    Check(status.multiplier == 2, name + ": keyed by 2 refreshes per real frame (" + std::to_string(status.multiplier) +
                                      ")");
    Check(status.lead_ring_downs >= 1 && status.lead_ceiling == 5 && status.lead_slots == 5,
          name + ": the ceiling comes below the fixed 2x floor of 6 (" + window.Text() + ")");
}

// One Dynamic ceiling covers 1.5 to 2.5 refreshes per real frame: lowered
// to 6 for the game of TestLeadCeilingDynamicFollowsSpacing, it goes
// once the same run slows to two or three refreshes a real frame, where the
// ring holds a lead more for each third of a refresh.
void TestLeadCeilingDynamicSlowsDown() {
    const std::string name = "ring ceiling, Dynamic slows down";
    CeilingGame game(true, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::kDynamic);
    game.presenter.SetDynamicPolicy(GuardDynamic());
    game.presenter.SetLeadPolicy(PinnedLead(8, true));
    const auto fast = QuadTicks(game.runtime, {1, 2, 2});
    auto composing = [&] {
        const FrameGenStatus status = game.presenter.Status();
        return status.threaded && status.quad && !status.standby;
    };
    game.Run(3000ms, fast, composing);
    Check(composing(), name + ": composing under Dynamic");
    game.Run(2500ms, fast, [&] { return game.presenter.Status().lead_ceiling == 6; });
    const FrameGenStatus lowered = game.presenter.Status();
    Check(lowered.lead_ceiling == 6, name + ": the ceiling came down to 6 (" + std::to_string(lowered.lead_ceiling) +
                                         ")");
    const CeilingWindow window = MeasureCeiling(game, 1500ms, QuadTicks(game.runtime, {2, 2, 3}));
    const FrameGenStatus& status = window.after;
    std::cerr << "  " << name << ": " << lowered.refreshes_per_real_frame << " then "
              << status.refreshes_per_real_frame << " refreshes per real frame: " << window.Text() << std::endl;
    Check(game.Ordered() && composing(), name + ": calls stayed ordered, still composing");
    Check(status.refreshes_per_real_frame >= 2.0 && status.lead_ceiling == 0,
          name + ": slowed, the ceiling goes (" + window.Text() + ")");
}

// A real frame captured 150 ms late now and then: refreshes that needed it
// show the frame before moved on past itself (the fallback), whose previous
// images are long replaced. That is the capture's lateness, not the lead's:
// the ceiling stays.
void TestLeadCeilingIgnoresFallbackExhaustion() {
    const std::string name = "ring ceiling, late captures";
    _putenv_s("VECTORXR_FRAMEGEN_GPU_AHEAD", "off"); // the game's waits are not held for its GPU
    CeilingGame game(false, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::k2);
    _putenv_s("VECTORXR_FRAMEGEN_GPU_AHEAD", "");
    game.presenter.SetLeadPolicy(PinnedLead(7, true));
    int frames = 0;
    game.app->before_release = [&] { game.gpu.capture_lag = ++frames % 15 == 0 ? 150ms : 0us; };
    game.Frames(3);
    const CeilingWindow window = MeasureCeiling(game, 2000ms, {5500us});
    const FrameGenStatus& status = window.after;
    std::cerr << "  " << name << ": " << window.Text() << std::endl;
    Check(game.Ordered(), name + ": calls stayed ordered");
    Check(window.Exhausted() > 0, name + ": refreshes found their frame's images replaced (" + window.Text() + ")");
    Check(status.lead_ring_downs == 0 && status.lead_ceiling == 0 && status.lead_slots == 7,
          name + ": the ceiling and the lead stay (" + window.Text() + ")");
}

// The presenter thread itself late (the runtime slow to hand its output
// images back, 9 ms a refresh): a moved refresh at a lead the ring holds by
// half a refresh is written past the capture that replaces its frame's
// previous images. That is not the lead's doing: ignored, and the lead
// stays. At 4 ms the same lead moves its refreshes.
void TestLeadCeilingIgnoresLateWrites() {
    for (const int total_us : {9000, 4000}) {
        const std::string name = "ring ceiling, output waits of " + std::to_string(total_us / 1000) + " ms";
        CeilingGame game(false, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::k2);
        game.presenter.SetLeadPolicy(PinnedLead(7, true));
        game.Frames(3);
        // Two output images a refresh (one per view), waited one after the other.
        g_wait_image_delay = std::chrono::microseconds(total_us / 2);
        game.Run(1000ms, {5500us});
        const CeilingWindow window = MeasureCeiling(game, 1000ms, {5500us});
        g_wait_image_delay = std::chrono::microseconds(0);
        const FrameGenStatus& status = window.after;
        std::cerr << "  " << name << ": " << window.Text() << std::endl;
        Check(game.Ordered(), name + ": calls stayed ordered");
        if (total_us > 5000) {
            Check(window.Exhausted() > static_cast<std::uint64_t>(window.refreshes / 5),
                  name + ": moved refreshes are written too late for their frame's images (" + window.Text() + ")");
            Check(status.ring_short > 0 && status.ring_short_ignored == status.ring_short,
                  name + ": ...each found so after the presenter thread's own lateness, ignored (" + window.Text() +
                      ")");
            Check(status.lead_ring_downs == 0 && status.lead_slots == 7,
                  name + ": the ceiling and the lead stay (" + window.Text() + ")");
        } else {
            Check(window.Exhausted() <= static_cast<std::uint64_t>(window.refreshes / 50),
                  name + ": the lead's refreshes move their frame (" + window.Text() + ")");
        }
    }
}

// A canvas short of video memory keeps a ring of three (as in
// TestJitRingExhaustion): its frames reach the GPU late, the lead grows past
// what the ring holds, and refreshes show exact copies. A ring of three
// moves the ceiling for no lead (it would lower the lead the game needs).
void TestLeadCeilingInactiveOnShortRing() {
    const std::string name = "ring ceiling, a ring of three";
    CeilingGame game(false, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::k2);
    game.gpu.capture_lag = 40ms;
    game.gpu.memory_pressure = true;
    game.presenter.SetLeadPolicy(PinnedLead(0, true));
    game.Frames(3);
    const CeilingWindow window = MeasureCeiling(game, 1200ms, kLightWork);
    const FrameGenStatus& status = window.after;
    std::cerr << "  " << name << ": " << window.Text() << std::endl;
    Check(game.Ordered(), name + ": calls stayed ordered");
    Check(status.lead_slots >= 4 && status.ring_exhausted > 10,
          name + ": the lead grew and refreshes found their frame's images replaced (" + window.Text() + ")");
    Check(status.lead_ceiling == 0 && status.lead_ring_downs == 0, name + ": the ceiling stays (" + window.Text() + ")");
}

// The switch and what the log says: on by default and with
// VECTORXR_FRAMEGEN_LEAD_CEILING=ring (or on), off with =off, the variable
// outranking a lead policy set after Start that says otherwise (off for
// =ring and =on, on for =off). Every session log names its arm,
// and the summaries carry the ceiling, its moves and the ring-short
// refreshes (counted, and what the ceiling would have done, when off).
void TestLeadCeilingSummaryAndSwitch() {
    std::string outer;
    if (const char* value = std::getenv("VECTORXR_FRAMEGEN_LEAD_CEILING")) outer = value;
    for (const char* setting : {"", "ring", "on", "off"}) {
        const bool off = std::string(setting) == "off";
        const std::string name = std::string("ring ceiling switch ") + (*setting ? setting : "(unset)");
        SessionLog log(std::string("ring-ceiling-") + (*setting ? setting : "unset"));
        _putenv_s("VECTORXR_FRAMEGEN_LEAD_CEILING", setting);
        CeilingGame game(false, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::k2, log.logger.get());
        _putenv_s("VECTORXR_FRAMEGEN_LEAD_CEILING", outer.c_str());
        game.presenter.SetSummaryInterval(300ms);
        // The variable outranks it: unset, the policy's own (on) applies.
        game.presenter.SetLeadPolicy(PinnedLead(8, !*setting || off));
        game.Frames(3);
        game.Run(2000ms, {5500us});
        const FrameGenStatus status = game.presenter.Status();
        game.presenter.Stop();
        Check(game.Ordered(), name + ": calls stayed ordered");
        const std::vector<std::string> started = log.Lines("Frame Generation: the lead's ceiling");
        const std::vector<std::string> summaries = log.Lines("threaded=1");
        Check(started.size() == 1, name + ": the start names the arm (" + std::to_string(started.size()) + " lines)");
        Check(summaries.size() >= 3, name + ": summaries while engaged (" + std::to_string(summaries.size()) + ")");
        const std::string& line = started.front();
        const std::string& last = summaries.back();
        const std::size_t lead_at = last.find(", leadSlots=");
        const std::size_t ring_at = last.find(", ringExhausted=");
        const std::size_t ring_end = last.find(", staleSkipped=");
        if (lead_at != std::string::npos && ring_at != std::string::npos && ring_end != std::string::npos) {
            std::cerr << "  " << name << ": " << last.substr(lead_at + 2, last.find(", leadFloor=") - lead_at - 2)
                      << last.substr(ring_at, ring_end - ring_at) << std::endl;
        }
        const auto any = [&](const std::string& text) {
            return std::any_of(summaries.begin(), summaries.end(),
                               [&](const std::string& summary) { return summary.find(text) != std::string::npos; });
        };
        if (!off) {
            Check(line.find(*setting ? "(VECTORXR_FRAMEGEN_LEAD_CEILING=ring)." : "(default;") != std::string::npos,
                  name + ": the start says the ceiling follows the ring (" + line + ")");
            Check(last.find(", ringCeiling=7") != std::string::npos &&
                      last.find(", leadSlots=7 (ring cap)") != std::string::npos &&
                      last.find(", ringShort=") != std::string::npos,
                  name + ": the summary shows the ceiling (" + last + ")");
            Check(any(", ringMoves=-1/+0"), name + ": ...and the window that lowered it (" + last + ")");
            Check(status.lead_ceiling == 7 && status.lead_ceiling_on, name + ": Status has the ceiling");
        } else {
            Check(line.find("ring-short refreshes are counted only (VECTORXR_FRAMEGEN_LEAD_CEILING=off).") !=
                      std::string::npos,
                  name + ": the start says the ceiling is off (" + line + ")");
            Check(last.find(", ringCeiling=off") != std::string::npos &&
                      last.find(", leadSlots=8 (cap)") != std::string::npos,
                  name + ": the summary shows the ceiling off, the lead at its cap (" + last + ")");
            std::uint64_t would = 0;
            for (const std::string& summary : summaries) {
                if (const auto value = SummaryValues(summary, "ringWould")) would += static_cast<std::uint64_t>(value->first);
            }
            Check(would > 0 && would <= status.ring_short_would,
                  name + ": ...and what it would have done (" + std::to_string(would) + ", " + last + ")");
            Check(status.ring_short_would == 1,
                  name + ": ...one lowering, not one for every ring-short pair at 8 (" +
                      std::to_string(status.ring_short_would) + ")");
            Check(status.lead_ceiling == 0 && !status.lead_ceiling_on && status.lead_slots == 8,
                  name + ": Status has no ceiling");
        }
    }
}

// Captured 83 ms after its release, a real frame is late at a lead of 7 and
// on time at 8; the ring holds 7. At 7 a late frame's refresh shows the frame
// before moved past itself, which stands where it stood at 8, its previous
// images as gone: a refresh lower costs as many refreshes their images and
// adds the lateness. So each lowering is judged as a probe: frames late at 7
// within judge in two hitch events (late frame after frame, the second a
// hitch_span, 250 ms, after the first) put 8 back at once, and 8 is kept for
// explore_max (1600 ms here) before the ring tries 7 again. Nothing is raised
// by the retry wait, a hitch_span of frames are late for each lowering
// (about 16, against 5 when two late frames in ten undid it, which a lone
// hitch did too: TestLeadCeilingActsThroughHitches), and no more refreshes find
// their images replaced than at 8 with the ceiling off.
void TestLeadCeilingRetriesWhenLate() {
    struct Arm {
        std::uint64_t exhausted{0};
        std::uint64_t late{0};
        FrameGenStatus status;
        std::vector<double> lowered_at; // seconds into the run
        std::uint32_t lowest{std::numeric_limits<std::uint32_t>::max()};
        std::uint32_t highest{0};
    };
    Arm arms[2];
    for (const bool on : {true, false}) {
        Arm& arm = arms[on ? 0 : 1];
        const std::string name = std::string("ring ceiling retries") + (on ? "" : " (off)");
        _putenv_s("VECTORXR_FRAMEGEN_GPU_AHEAD", "off");
        CeilingGame game(false, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::k2);
        _putenv_s("VECTORXR_FRAMEGEN_GPU_AHEAD", "");
        FrameGenLeadPolicy policy;
        policy.probe_after = 600s;
        policy.judge = 300ms;
        policy.explore_after = 400ms;
        policy.explore_max = 1600ms;
        policy.ring_ceiling = on;
        game.presenter.SetLeadPolicy(policy);
        game.gpu.capture_lag = 77500us;
        game.Frames(3);
        const FrameGenStatus before = game.presenter.Status();
        const auto start = std::chrono::steady_clock::now();
        std::uint64_t downs = before.lead_ring_downs;
        game.Run(7000ms, {5500us}, [&] {
            const FrameGenStatus now = game.presenter.Status();
            const double at = Seconds(std::chrono::steady_clock::now() - start);
            if (now.lead_ring_downs > downs) {
                downs = now.lead_ring_downs;
                arm.lowered_at.push_back(at);
            }
            if (at >= 1.0) {
                arm.lowest = std::min(arm.lowest, now.lead_slots);
                arm.highest = std::max(arm.highest, now.lead_slots);
            }
            return false;
        });
        arm.status = game.presenter.Status();
        arm.exhausted = arm.status.ring_exhausted - before.ring_exhausted;
        arm.late = (arm.status.late_cpu - before.late_cpu) + (arm.status.late_gpu - before.late_gpu);
        std::string times;
        for (const double at : arm.lowered_at) times += (times.empty() ? "" : ", ") + std::to_string(at);
        std::cerr << "  " << name << ": lead " << arm.lowest << "-" << arm.highest << " after 1 s, ring moves -"
                  << arm.status.lead_ring_downs << "/+" << arm.status.lead_ring_raises << " (lowered at " << times
                  << " s), undone " << arm.status.lead_ring_undone << ", held " << arm.status.lead_ring_held
                  << ", refused " << arm.status.lead_ring_refused << ", " << arm.exhausted
                  << " found their images replaced (" << arm.status.ring_short - before.ring_short
                  << " the refresh's own frame a capture short), " << arm.late << " late" << std::endl;
        Check(game.Ordered(), name + ": calls stayed ordered");
    }
    const Arm& on = arms[0];
    const Arm& off = arms[1];
    const std::uint64_t downs = on.status.lead_ring_downs;
    const std::uint64_t undone = on.status.lead_ring_undone;
    Check(downs >= 2 && downs <= 6 && undone + 1 >= downs && undone <= downs && on.status.lead_ring_raises == 0,
          "ring ceiling retries: each lowering is undone at once, none waits to be raised (-" + std::to_string(downs) +
              "/+" + std::to_string(on.status.lead_ring_raises) + ", undone " + std::to_string(undone) + ")");
    Check(on.status.lead_ring_held > 0, "ring ceiling retries: ...and 8 is kept for a while after each");
    for (std::size_t i = 1; i < on.lowered_at.size(); ++i) {
        const double gap = on.lowered_at[i] - on.lowered_at[i - 1];
        Check(gap >= 1.5, "ring ceiling retries: the ring tries 7 again only after explore_max (" +
                              std::to_string(gap) + " s)");
    }
    Check(on.lowest >= 7 && on.highest <= 8,
          "ring ceiling retries: the lead stays at 7-8 (" + std::to_string(on.lowest) + "-" +
              std::to_string(on.highest) + ")");
    Check(on.late <= off.late + 20 * downs, "ring ceiling retries: a hitch_span's frames are late for each lowering (" +
                                                std::to_string(on.late) + " vs " + std::to_string(off.late) +
                                                " off, " + std::to_string(downs) + " lowerings)");
    Check(on.exhausted <= off.exhausted + off.exhausted / 10 + 5,
          "ring ceiling retries: no more refreshes find their images replaced (" + std::to_string(on.exhausted) +
              " vs " + std::to_string(off.exhausted) + " off)");
}

// Leads the ring holds move nothing: a game working 20 ms after each wait
// (its frames captured 8 refreshes and 20 ms later) at a lead of 8, and
// Interpolate at 2x, whose ring of five holds 8 whatever the capture timing
// (FrameGenRingLeadFloor).
void TestLeadCeilingKeepsLeadTheRingHolds() {
    struct Case {
        const char* name;
        FrameGenSynthesisMode mode;
        std::chrono::microseconds work;
        std::chrono::microseconds lag;
    };
    for (const Case& test : {Case{"ring ceiling, lead the ring holds", FrameGenSynthesisMode::kExtrapolate, 20000us, 60000us},
                             Case{"ring ceiling, Interpolate", FrameGenSynthesisMode::kInterpolate, 5500us, 0us}}) {
        const std::string name = test.name;
        CeilingGame game(false, test.mode, FrameGenMultiplier::k2);
        game.gpu.capture_lag = test.lag;
        game.presenter.SetLeadPolicy(PinnedLead(8, true));
        game.Frames(3);
        game.Run(1000ms, {test.work});
        const CeilingWindow window = MeasureCeiling(game, 1000ms, {test.work});
        const FrameGenStatus& status = window.after;
        std::cerr << "  " << name << ": " << window.Text() << std::endl;
        Check(game.Ordered(), name + ": calls stayed ordered");
        Check(status.ring_short == 0 && status.lead_ring_downs == 0 && status.lead_ceiling == 0 &&
                  status.lead_slots == 8 && window.Exhausted() <= 2,
              name + ": nothing found the ring short, the lead stays (" + window.Text() + ")");
    }
}

// A lead the policy's probe found the game needs is not the ring's: first
// frames captured 83 ms after release, 15 ms of it the game's own work (the
// ring holds 8, a probe to 7 fails), then the same capture with 3 ms of work
// (the ring holds 7). A failed probe says only that frames were late a
// refresh below, which a hitch says too: the ceiling tries 7 itself, frames
// late at it frame after frame put 8 back at once (two late events), and the
// ring then holds the ceiling at 8.
void TestLeadCeilingRespectsProvenLead() {
    const std::string name = "ring ceiling, proven lead";
    CeilingGame game(false, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::k2);
    FrameGenLeadPolicy policy;
    policy.probe_after = 250ms;
    policy.judge = 300ms;
    policy.explore_after = 10s;
    policy.ring_ceiling = true;
    game.presenter.SetLeadPolicy(policy);
    game.gpu.capture_lag = 68ms;
    game.Frames(3);
    game.Run(2500ms, {15000us});
    const FrameGenStatus proven = game.presenter.Status();
    game.gpu.capture_lag = 80ms;
    std::uint32_t lowest = proven.lead_slots;
    std::uint32_t highest = proven.lead_slots;
    game.Run(1500ms, {3000us}, [&] {
        const std::uint32_t lead = game.presenter.Status().lead_slots;
        lowest = std::min(lowest, lead);
        highest = std::max(highest, lead);
        return false;
    });
    const FrameGenStatus after = game.presenter.Status();
    std::cerr << "  " << name << ": lead " << proven.lead_slots << " (floor " << proven.lead_floor << ", "
              << proven.lead_probes_failed << " probes failed), then " << lowest << "-" << highest
              << ": ring short +" << after.ring_short - proven.ring_short << " (ignored +"
              << after.ring_short_ignored - proven.ring_short_ignored << "), held " << after.lead_ring_held
              << ", ring moves -" << after.lead_ring_downs << "/+" << after.lead_ring_raises << ", undone "
              << after.lead_ring_undone << std::endl;
    Check(game.Ordered(), name + ": calls stayed ordered");
    Check(proven.lead_slots == 8 && proven.lead_probes_failed >= 1,
          name + ": a probe below 8 failed (lead " + std::to_string(proven.lead_slots) + ", " +
              std::to_string(proven.lead_probes_failed) + " failed)");
    Check(after.ring_short > proven.ring_short && after.lead_ring_downs == 1 && after.lead_ring_undone == 1 &&
              after.lead_ring_held >= 1,
          name + ": the ring is short at 8, its one lowering undone, then held (held " +
              std::to_string(after.lead_ring_held) + ", lowered " + std::to_string(after.lead_ring_downs) +
              ", undone " + std::to_string(after.lead_ring_undone) + ")");
    Check(lowest >= 7 && highest == 8 && after.lead_slots == 8 && after.lead_floor == 8,
          name + ": the lead is 8 again, as is the lowest known to hold (" + std::to_string(lowest) + "-" +
              std::to_string(highest) + ", floor " + std::to_string(after.lead_floor) + ")");
}

// A presenter run's ceiling is not the next one's (another mode, rate or
// engagement): restarted, the lead is measured afresh with no ceiling.
void TestLeadCeilingResetsOnRestart() {
    const std::string name = "ring ceiling reset";
    CeilingGame game(false, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::k2);
    game.presenter.SetLeadPolicy(PinnedLead(8, true));
    game.Frames(3);
    game.Run(3000ms, {5500us}, [&] { return game.presenter.Status().lead_ceiling != 0; });
    const FrameGenStatus formed = game.presenter.Status();
    Check(formed.lead_ceiling == 7, name + ": a ceiling formed (" + std::to_string(formed.lead_ceiling) + ")");
    game.presenter.SetLeadPolicy({});
    game.presenter.Toggle();
    game.Frames(4);
    Check(!game.presenter.Status().threaded, name + ": toggled off, the presenter thread stopped");
    game.presenter.Toggle();
    game.Run(3000ms, {1000us}, [&] { return game.presenter.Status().threaded; });
    game.Run(30ms, {1000us});
    const FrameGenStatus restarted = game.presenter.Status();
    Check(game.Ordered(), name + ": calls stayed ordered");
    Check(restarted.threaded && restarted.lead_ceiling == 0 && restarted.lead_slots <= 2,
          name + ": the restarted presenter thread has no ceiling and measures its lead afresh (ceiling " +
              std::to_string(restarted.lead_ceiling) + ", lead " + std::to_string(restarted.lead_slots) + ")");
}

// The GPU-bound game of RunLeadAfterHitches (19 ms of GPU a frame, three
// frames queued, Dynamic at its own ~52 fps) climbs to a lead of 8 while it
// settles, and the fake's ring is a capture short at 7 and 8. Its frames
// are late a refresh below those leads then (a probe from 8 fails, as does
// a lowering of the ceiling to 7), so the ceiling cannot spare it those
// refreshes: the policy brings the lead down to 5 itself once the game has
// settled (about 3 s in, when every frame at 8 finds its images replaced),
// and the ring follows. The ceiling must cost little on the way: a lowering
// from 8 that comes as the policy's calm probe from 8 is already due is that
// probe (failed, the policy's next waits explore_after, doubling); any other
// is a trial whose undoing puts the policy's floors and calm time back, so
// the policy's own probes keep their times; and none comes while the
// policy's probe or step down is judged. Judged apart, the policy failed
// its own probe from 8 after the lowering's, came down from 8 0.35 s later
// and was held at 6 for 1.4 s, its step down dropped unjudged: 40 refreshes
// found their images replaced against 29 off. A failed probe of the
// policy's no longer keeps 8 for the ring (a hitch fails one too), so the
// ceiling tries 7 itself about twice while the game settles, each time late
// for a hitch_span (two late events undo it; here shortened with the
// policy's other windows, to 50 ms in 400 ms): a few frames more are late
// for each, and no more refreshes find their images replaced. In this fake
// that is a trade with no gain: both lowerings undone (2 in every run), 5-8
// frames more late than off and as many refreshes finding their images
// replaced. The lowerings undone are bounded, so the allowance for each
// cannot grow with them; the cost of a lowering at the field's windows (a
// hitch_span of 250 ms in 2 s) is TestLeadCeilingRetriesWhenLate's.
void TestLeadCeilingGpuBoundTrade() {
    struct Arm {
        std::uint64_t exhausted{0};
        std::uint64_t late{0};
        FrameGenStatus status;
    };
    Arm arms[2];
    for (const bool on : {true, false}) {
        Arm& arm = arms[on ? 0 : 1];
        const std::string name = std::string("ring ceiling, GPU-bound") + (on ? "" : " (off)");
        CeilingGame game(false, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::kDynamic);
        game.gpu.game_gpu = 19ms;
        game.gpu.frames_ahead = 3;
        FrameGenLeadPolicy policy;
        policy.probe_after = 250ms;
        policy.judge = 200ms;
        policy.explore_after = 700ms;
        policy.explore_max = 1400ms;
        // The hitch events that judge the ring's lowerings, shortened with
        // the rest (a hitch_span of 250 ms is 13 of this game's frames).
        policy.hitch_span = 50ms;
        policy.event_window = 400ms;
        policy.ring_ceiling = on;
        game.presenter.SetLeadPolicy(policy);
        game.app->before_release = [&] { game.gpu.GameFrame(); };
        game.Frames(3);
        game.Run(3000ms, {6ms}, [&] { return Engaged(game.presenter); });
        Check(Engaged(game.presenter), name + ": Dynamic engages for the GPU-bound game");
        const FrameGenStatus before = game.presenter.Status();
        const bool trace = std::getenv("FG_TEST_LEAD_TRACE") != nullptr;
        const auto trace_start = std::chrono::steady_clock::now();
        FrameGenStatus traced = before;
        auto polled = trace_start;
        game.Run(6000ms, {6ms}, [&] {
            // Polled every 40 ms: Status at every frame moved the game's timing.
            if (!trace || std::chrono::steady_clock::now() - polled < 40ms) return false;
            polled = std::chrono::steady_clock::now();
            const FrameGenStatus now = game.presenter.Status();
            if (now.lead_slots != traced.lead_slots || now.lead_ceiling != traced.lead_ceiling ||
                now.lead_floor != traced.lead_floor) {
                std::cerr << "    " << Seconds(std::chrono::steady_clock::now() - trace_start) << " s: lead "
                          << now.lead_slots << " floor " << now.lead_floor << " ceiling " << now.lead_ceiling
                          << " exhausted +" << now.ring_exhausted - before.ring_exhausted << " short +"
                          << now.ring_short - before.ring_short << " late +"
                          << (now.late_cpu - before.late_cpu) + (now.late_gpu - before.late_gpu) << " probes "
                          << now.lead_probes << "/" << now.lead_probes_failed << " held " << now.lead_ring_held
                          << std::endl;
                traced = now;
            }
            return false;
        });
        arm.status = game.presenter.Status();
        arm.exhausted = arm.status.ring_exhausted - before.ring_exhausted;
        arm.late = (arm.status.late_cpu - before.late_cpu) + (arm.status.late_gpu - before.late_gpu);
        std::cerr << "  " << name << ": lead " << arm.status.lead_slots << " (floor " << arm.status.lead_floor
                  << ", ceiling " << arm.status.lead_ceiling << ", ring moves -" << arm.status.lead_ring_downs << "/+"
                  << arm.status.lead_ring_raises << ", undone " << arm.status.lead_ring_undone << ", refused "
                  << arm.status.lead_ring_refused << ", held " << arm.status.lead_ring_held << "), " << arm.exhausted
                  << " found their images replaced (" << arm.status.ring_short - before.ring_short
                  << " the refresh's own frame a capture short), " << arm.late << " late" << std::endl;
        Check(game.Ordered(), name + ": calls stayed ordered");
    }
    const Arm& on = arms[0];
    const Arm& off = arms[1];
    Check(off.exhausted > 20, "ring ceiling, GPU-bound: off, the fake's ring is short for the lead (" +
                                  std::to_string(off.exhausted) + ")");
    Check(on.status.lead_ring_refused <= 2,
          "ring ceiling, GPU-bound: frames late at a lowered ceiling put it back, not left to wait (refused " +
              std::to_string(on.status.lead_ring_refused) + ", undone " + std::to_string(on.status.lead_ring_undone) +
              ")");
    Check(on.status.lead_ring_undone <= 2,
          "ring ceiling, GPU-bound: the ceiling tries 7 about twice while the game settles (undone " +
              std::to_string(on.status.lead_ring_undone) + " of " + std::to_string(on.status.lead_ring_downs) + ")");
    Check(on.exhausted <= off.exhausted + std::max<std::uint64_t>(5, off.exhausted / 10),
          "ring ceiling, GPU-bound: no more refreshes find their images replaced (" + std::to_string(on.exhausted) +
              " vs " + std::to_string(off.exhausted) + " off)");
    Check(on.late <= off.late + std::max<std::uint64_t>(5, off.late / 10) + 5 * on.status.lead_ring_undone,
          "ring ceiling, GPU-bound: ...nor are frames more often late, but for each lowering undone (" +
              std::to_string(on.late) + " vs " + std::to_string(off.late) + " off, " +
              std::to_string(on.status.lead_ring_undone) + " undone)");
}

// What a run of RunCeilingHitches measured.
struct CeilingHitchRun {
    FrameGenStatus switched; // as the 66 ms capture began
    FrameGenStatus before;   // at the measurement's start
    FrameGenStatus after;    // at its end
    std::uint64_t exhausted{0};
    std::uint64_t late{0};
    int refreshes{0};
    std::uint32_t lowest{std::numeric_limits<std::uint32_t>::max()};
    std::uint32_t highest{0};

    std::string Text() const {
        return "lead " + std::to_string(before.lead_slots) + " (ceiling " + std::to_string(before.lead_ceiling) +
               ") then " + std::to_string(lowest) + "-" + std::to_string(highest) + ", floor " +
               std::to_string(switched.lead_floor) + " -> " + std::to_string(after.lead_floor) + ", ring moves -" + std::to_string(after.lead_ring_downs) + "/+" +
               std::to_string(after.lead_ring_raises) + ", undone " + std::to_string(after.lead_ring_undone) +
               ", held " + std::to_string(after.lead_ring_held) + ", refused " +
               std::to_string(after.lead_ring_refused) + "; the policy's steps down " +
               std::to_string(after.lead_downs) + " (undone " + std::to_string(after.lead_downs_undone) +
               "), probes " + std::to_string(after.lead_probes) + "/" + std::to_string(after.lead_probes_failed) +
               "; " + std::to_string(exhausted) + " of " + std::to_string(refreshes) +
               " refreshes found their images replaced, " + std::to_string(late) + " late";
    }
};

// DCS on Virtual Desktop (Pierpaolo, 2026-10-20, Fixed 2x Extrapolate, lead
// 8 from hitches, three of the policy's steps down undone and no calm probe
// in 30 s, 198 refreshes finding their images replaced): a game captured
// 66 ms after release (on time at a lead of 7, a refresh to spare at 8) that
// works 5.5 ms after each wait (the canvas's ring of five holds 7, not 8),
// and stalls 150 ms (three frames of 50 ms) every 112 frames, about 2.5 s,
// under the lead policy's defaults. Frame by frame each stall is two late
// frames and more: it steps the lead up, to 8, and fails each step down from
// it within judge (3 s), which makes 8 the lowest lead known to hold, so the
// next waits explore_after from a calm the next stall resets. With hitch
// events a stall is one event and raises nothing: a slow stretch first
// (2 s of 20 ms of work captured 60 ms later: the lead 8, which the ring
// holds there) leaves the lead at 8, and the stalls fail its steps down.
// Measured 6 s after 6 s of the stalls. `proven_first`: in Pierpaolo's order,
// the stalls first come with 20 ms of work captured 51.5 ms after release (as
// late after each wait as the 66 ms capture, a refresh to spare at 8; the
// ring holds 8 there) until a step down of the policy's from 8 has failed, 8
// the lowest lead known to hold, and only then is the ring short at 8.
// (Captured 60 ms later, 8 has no refresh to spare: no step down.)
// `stall_every`: frames from one stall to the next (112, about 2.5 s; 64,
// about 1.5 s, closer than event_window).
CeilingHitchRun RunCeilingHitches(bool on, bool hitch_events, bool proven_first = false,
                                  std::size_t stall_every = 112) {
    const std::string name = std::string("ring ceiling, hitches") + (hitch_events ? " (hitch events)" : "") +
                             (proven_first ? " (8 proven first)" : "") +
                             (stall_every != 112 ? " (every " + std::to_string(stall_every) + " frames)" : "") +
                             (on ? "" : " (off)");
    CeilingGame game(false, FrameGenSynthesisMode::kExtrapolate, FrameGenMultiplier::k2);
    FrameGenLeadPolicy policy;
    policy.hitch_events = hitch_events;
    policy.ring_ceiling = on;
    game.presenter.SetLeadPolicy(policy);
    const auto stalls = [&](std::chrono::microseconds work) {
        std::vector<std::chrono::microseconds> works(stall_every, work);
        std::fill(works.end() - 3, works.end(), 50ms);
        return works;
    };
    const std::vector<std::chrono::microseconds> works = stalls(5500us);
    game.Frames(3);
    if (hitch_events) {
        game.gpu.capture_lag = 60ms;
        game.Run(2000ms, {20000us});
    }
    CeilingHitchRun run;
    if (proven_first) {
        game.gpu.capture_lag = 51500us;
        game.Run(15000ms, stalls(20000us), [&] {
            const FrameGenStatus now = game.presenter.Status();
            return now.lead_slots == 8 && now.lead_floor == 8 && now.lead_downs_undone + now.lead_probes_failed >= 1;
        });
    }
    run.switched = game.presenter.Status();
    if (proven_first) {
        const FrameGenStatus& at = run.switched;
        std::cerr << "  " << name << ": first lead " << at.lead_slots << " (floor " << at.lead_floor
                  << ", ceiling " << at.lead_ceiling << ", ring moves -" << at.lead_ring_downs << "), the policy's steps down "
                  << at.lead_downs << " (undone " << at.lead_downs_undone << "), probes " << at.lead_probes << "/"
                  << at.lead_probes_failed << ", " << at.ring_short << " a capture short" << std::endl;
    }
    game.gpu.capture_lag = 66ms;
    game.Run(6000ms, works);
    run.before = game.presenter.Status();
    const std::size_t first = game.runtime.Submissions();
    game.Run(6000ms, works, [&] {
        const std::uint32_t lead = game.presenter.Status().lead_slots;
        run.lowest = std::min(run.lowest, lead);
        run.highest = std::max(run.highest, lead);
        return false;
    });
    run.after = game.presenter.Status();
    run.refreshes = static_cast<int>(game.runtime.Submissions() - first);
    run.exhausted = run.after.ring_exhausted - run.before.ring_exhausted;
    run.late = (run.after.late_cpu - run.before.late_cpu) + (run.after.late_gpu - run.before.late_gpu);
    std::cerr << "  " << name << ": " << run.Text() << std::endl;
    Check(game.Ordered(), name + ": calls stayed ordered");
    return run;
}

// A lone hitch says nothing of whether the ring holds a lead: the ceiling
// still comes down to what the ring holds, and stays through the stalls.
// Before, each stall's two late frames undid a lowering being judged, and
// any step down of the policy's a stall failed kept the lead for
// explore_max: the ceiling could not act in the window it exists for. Also
// in Pierpaolo's order (a step down from 8 failed before the ring was short
// there), and the boundary: stalls closer than event_window undo the
// lowering, as frames late at a lead too short do.
void TestLeadCeilingActsThroughHitches() {
    for (const bool hitch_events : {false, true}) {
        const std::string name = std::string("ring ceiling, hitches") + (hitch_events ? " (hitch events)" : "");
        const CeilingHitchRun on = RunCeilingHitches(true, hitch_events);
        const CeilingHitchRun off = RunCeilingHitches(false, hitch_events);
        // Off: the window the ceiling is for.
        Check(off.before.lead_slots == 8 && off.highest == 8 && off.after.lead_downs_undone >= 1,
              name + " (off): the stalls hold the lead at 8, failing the policy's steps down (" + off.Text() + ")");
        Check(off.exhausted > static_cast<std::uint64_t>(off.refreshes / 4),
              name + " (off): its moved refreshes find their frame's images replaced (" + off.Text() + ")");
        Check(on.before.lead_ceiling == 7 && on.after.lead_ceiling == 7 && on.after.lead_ring_downs >= 1,
              name + ": the ceiling comes down to what the ring holds (" + on.Text() + ")");
        Check(on.highest <= 7 && on.after.lead_ring_undone == 0 && on.after.lead_floor <= 7,
              name + ": ...and the lead stays there through the stalls, the policy's floor below 8 (" + on.Text() +
                  ")");
        Check(on.exhausted <= off.exhausted / 4 + 5,
              name + ": its refreshes move their frame again (" + std::to_string(on.exhausted) + " vs " +
                  std::to_string(off.exhausted) + " off found their images replaced)");
        Check(on.late <= off.late + std::max<std::uint64_t>(5, off.late / 10),
              name + ": ...and frames are no more often late (" + std::to_string(on.late) + " vs " +
                  std::to_string(off.late) + " off)");
    }
    {
        // Pierpaolo's order: a step down from 8 failed (by a stall) before
        // the ring was short there, 8 the lowest lead known to hold. That
        // says nothing of the ring: the ceiling still comes down to 7, and
        // the policy's floor with it, from 8.
        const std::string name = "ring ceiling, hitches (8 proven first)";
        const CeilingHitchRun on = RunCeilingHitches(true, false, true);
        const CeilingHitchRun off = RunCeilingHitches(false, false, true);
        Check(on.switched.lead_slots == 8 && on.switched.lead_floor == 8 &&
                  on.switched.lead_downs_undone + on.switched.lead_probes_failed >= 1 &&
                  on.switched.lead_ring_downs == 0,
              name + ": a step down from 8 failed first, 8 the lowest lead known to hold (" + on.Text() + ")");
        Check(on.after.lead_ceiling == 7 && on.after.lead_ring_downs >= 1 && on.after.lead_ring_undone == 0 &&
                  on.highest <= 7 && on.after.lead_floor <= 7,
              name + ": the ceiling comes down to 7 and stays, the floor from 8 with it (" + on.Text() + ")");
        Check(on.exhausted <= off.exhausted / 4 + 5,
              name + ": its refreshes move their frame again (" + std::to_string(on.exhausted) + " vs " +
                  std::to_string(off.exhausted) + " off found their images replaced)");
        Check(on.late <= off.late + std::max<std::uint64_t>(5, off.late / 10),
              name + ": ...and frames are no more often late (" + std::to_string(on.late) + " vs " +
                  std::to_string(off.late) + " off)");
    }
    {
        // The boundary: stalls closer than event_window (about 1.5 s apart)
        // are two late events while a lowering is judged, as a lead too
        // short is. The lowering is undone once, 8 is needed (the next
        // ring-short pairs at it held), and the lead stays at 8 as it does
        // off: the ceiling cannot tell these stalls from a lead too short.
        const std::string name = "ring ceiling, hitches (closer than event_window)";
        const CeilingHitchRun on = RunCeilingHitches(true, false, false, 64);
        const CeilingHitchRun off = RunCeilingHitches(false, false, false, 64);
        Check(on.after.lead_ring_downs == 1 && on.after.lead_ring_undone == 1 && on.after.lead_ring_held >= 1 &&
                  on.after.lead_ceiling == 0,
              name + ": the lowering is undone once and 8 kept (" + on.Text() + ")");
        Check(on.lowest == 8 && on.highest == 8 && off.highest == 8,
              name + ": the lead stays at 8, as off (" + on.Text() + "; off " + off.Text() + ")");
        Check(on.late <= off.late + std::max<std::uint64_t>(5, off.late / 10),
              name + ": frames are no more often late (" + std::to_string(on.late) + " vs " +
                  std::to_string(off.late) + " off)");
    }
}

namespace depthxr {
// Drives a presenter's lead policy and history-ring ceiling directly, frame
// by frame, without a presenter thread or a runtime: a canvas just in time
// at fixed 2x Extrapolate with the deep ring (it holds a lead of 6 at any
// capture timing), at 90 Hz. Each call stands for the presenter thread's,
// under the presenter's mutex.
class FrameGenLeadTestPeer {
  public:
    using Clock = std::chrono::steady_clock;
    struct State {
        std::uint32_t lead{0};
        std::uint32_t floor{0};
        std::uint32_t proven{0};
        bool floor_failed{false};
        Clock::time_point calm{};
        bool probe{false};      // a probe or step down judged...
        bool ring_probe{false}; // ...a lowering of the ceiling taken for the policy's calm probe
        std::uint32_t ceiling{0};
        std::uint32_t needed{0};
        std::uint64_t ring_downs{0};
        std::uint64_t ring_undone{0};
        std::uint64_t ring_held{0};
        std::uint64_t ring_raises{0};
        std::uint64_t ring_refused{0};
        std::uint64_t probes_failed{0};
        std::uint64_t downs_undone{0};
    };

    static void Prepare(FrameGenPresenter& presenter, const FrameGenLeadPolicy& policy) {
        FrameGenResolvedSettings settings;
        settings.enabled = true;
        settings.synthesis_mode = FrameGenSynthesisMode::kExtrapolate;
        settings.multiplier = FrameGenMultiplier::k2;
        presenter.Configure(settings);
        presenter.SetLeadPolicy(policy);
        std::scoped_lock lock(presenter.mutex_);
        presenter.jit_ = true;
        presenter.jit_interpolate_ = false;
        presenter.jit_canvas_ring_ = kFrameGenHistoryRingMax;
        presenter.last_period_ = kPeriod;
    }
    // The lead, the policy's floors and its calm time, as a run left them.
    static void Set(FrameGenPresenter& presenter, std::uint32_t lead, std::uint32_t floor, std::uint32_t proven,
                    bool floor_failed, Clock::time_point calm) {
        std::scoped_lock lock(presenter.mutex_);
        presenter.lead_slots_ = lead;
        presenter.lead_floor_ = floor;
        presenter.lead_floor_proven_ = proven;
        presenter.lead_floor_failed_ = floor_failed;
        presenter.lead_calm_since_ = calm;
        presenter.lead_probe_.reset();
        presenter.ClearLeadHistoryLocked();
    }
    // A real frame told the current lead, scored: late, or on time with
    // `slack_ms` to spare (more than 1.1 refreshes: a refresh to spare).
    static void Frame(FrameGenPresenter& presenter, bool late, double slack_ms = 0.0) {
        std::scoped_lock lock(presenter.mutex_);
        presenter.UpdateLeadLocked(late, late ? std::nullopt : std::optional<double>(slack_ms), presenter.lead_slots_,
                                   2);
    }
    // Real frame `id`, told the current lead: a moved refresh of it found its
    // previous images replaced, the presenter thread on time.
    static void RingShort(FrameGenPresenter& presenter, std::uint64_t id) {
        std::scoped_lock lock(presenter.mutex_);
        FrameGenPresenter::JitWrite write;
        write.ring_short = true;
        write.ring_short_id = id;
        write.ring_short_lead = presenter.lead_slots_;
        write.ring_short_multiplier = 2;
        write.ring_short_at = Clock::now();
        presenter.NoteRingShortLocked(write, write.ring_short_at, kPeriod);
    }
    // The ceiling's times moved `ago` earlier (its lowering, judge, retry
    // wait and last late event), as though that much had passed since.
    static void Age(FrameGenPresenter& presenter, Clock::duration ago) {
        std::scoped_lock lock(presenter.mutex_);
        FrameGenPresenter::LeadRing& ring = presenter.lead_ring_[2];
        if (ring.trial) *ring.trial -= ago;
        if (ring.late_event) *ring.late_event -= ago;
        ring.changed_at -= ago;
        ring.needed_at -= ago;
    }
    static State Get(FrameGenPresenter& presenter) {
        std::scoped_lock lock(presenter.mutex_);
        State state;
        state.lead = presenter.lead_slots_;
        state.floor = presenter.lead_floor_;
        state.proven = presenter.lead_floor_proven_;
        state.floor_failed = presenter.lead_floor_failed_;
        state.calm = presenter.lead_calm_since_;
        state.probe = presenter.lead_probe_.has_value();
        state.ring_probe = presenter.lead_probe_ && presenter.lead_probe_->ring;
        state.ceiling = presenter.lead_ring_[2].ceiling;
        state.needed = presenter.lead_ring_[2].needed;
        state.ring_downs = presenter.totals_.lead_ring_downs;
        state.ring_undone = presenter.totals_.lead_ring_undone;
        state.ring_held = presenter.totals_.lead_ring_held;
        state.ring_raises = presenter.totals_.lead_ring_raises;
        state.ring_refused = presenter.totals_.lead_ring_refused;
        state.probes_failed = presenter.totals_.lead_probes_failed;
        state.downs_undone = presenter.totals_.lead_downs_undone;
        return state;
    }
};
} // namespace depthxr

std::string LeadStateText(const FrameGenLeadTestPeer::State& state) {
    return "lead " + std::to_string(state.lead) + ", floor " + std::to_string(state.floor) + "/" +
           std::to_string(state.proven) + (state.floor_failed ? " failed" : "") + ", ceiling " +
           std::to_string(state.ceiling) + " (needed " + std::to_string(state.needed) + ")" +
           (state.ring_probe ? ", ring probe" : state.probe ? ", probe" : "") + ", ring -" +
           std::to_string(state.ring_downs) + " undone " + std::to_string(state.ring_undone) + " held " +
           std::to_string(state.ring_held) + " raised " + std::to_string(state.ring_raises) + " refused " +
           std::to_string(state.ring_refused) + ", probes failed " + std::to_string(state.probes_failed) +
           ", steps down undone " + std::to_string(state.downs_undone);
}

// The ceiling's lowerings against the lead policy's own state, frame by frame
// (FrameGenLeadTestPeer): probes 1 s apart, judged 500 ms, explore waits of
// 700 ms, hitch events 40 ms long and paired within 400 ms.
// - A lowering whose policy calm probe is 300 ms off (within judge, not
//   already due) is a trial of its own: a lone hitch leaves it, a second
//   late event undoes it, and the policy's floors, proven lead and calm time
//   come back as they were (its next probe keeps its time); the lead it
//   lowered is then kept.
// - None comes while a step down of the policy's is judged; the next
//   ring-short pair after its verdict lowers it.
// - One as the policy's calm probe is due is that probe: undone, it fails as
//   the policy's (the lead lowered the lowest known to hold), not counted as
//   a failed probe; held, the lead below is the lowest known to hold.
// - A step down of the policy's that a hitch failed does not keep the lead:
//   the next ring-short pair lowers it.
void TestLeadCeilingProbeAndTrial() {
    using Peer = FrameGenLeadTestPeer;
    using Clock = std::chrono::steady_clock;
    FrameGenLeadPolicy policy;
    policy.probe_after = 1000ms;
    policy.judge = 500ms;
    policy.explore_after = 700ms;
    policy.explore_max = 1400ms;
    policy.hitch_span = 40ms;
    policy.event_window = 400ms;
    policy.ring_ceiling = true;
    const auto pair = [](FrameGenPresenter& presenter, std::uint64_t id) {
        Peer::RingShort(presenter, id);
        Peer::RingShort(presenter, id + 1);
    };
    const auto spare = [](FrameGenPresenter& presenter, int frames) {
        for (int i = 0; i < frames; ++i) Peer::Frame(presenter, false, 20.0);
    };
    {
        const std::string name = "ring ceiling trial";
        FrameGenPresenter presenter;
        Peer::Prepare(presenter, policy);
        const Clock::time_point calm = Clock::now() - 400ms;
        Peer::Set(presenter, 8, 8, 8, false, calm);
        pair(presenter, 1);
        const Peer::State lowered = Peer::Get(presenter);
        Check(lowered.lead == 7 && lowered.ceiling == 7 && lowered.ring_downs == 1 && !lowered.probe,
              name + ": lowered as a trial of its own, the policy's probe 300 ms off (" + LeadStateText(lowered) +
                  ")");
        Peer::Frame(presenter, true);
        Peer::Frame(presenter, true);
        const Peer::State hitch = Peer::Get(presenter);
        Check(hitch.lead == 7 && hitch.ceiling == 7 && hitch.ring_undone == 0,
              name + ": a lone hitch leaves it (" + LeadStateText(hitch) + ")");
        std::this_thread::sleep_for(60ms);
        Peer::Frame(presenter, true);
        const Peer::State undone = Peer::Get(presenter);
        Check(undone.lead == 8 && undone.ceiling == 0 && undone.ring_undone == 1 && undone.needed == 8,
              name + ": a second late event undoes it, 8 kept (" + LeadStateText(undone) + ")");
        Check(undone.floor == 8 && undone.proven == 8 && !undone.floor_failed && undone.calm == calm && !undone.probe,
              name + ": ...and the policy's floors and calm time are as before it (" + LeadStateText(undone) + ")");
        pair(presenter, 3);
        const Peer::State held = Peer::Get(presenter);
        Check(held.lead == 8 && held.ring_downs == 1 && held.ring_held == 1,
              name + ": the next ring-short pair at 8 is held (" + LeadStateText(held) + ")");
    }
    {
        const std::string name = "ring ceiling during a step down";
        FrameGenPresenter presenter;
        Peer::Prepare(presenter, policy);
        Peer::Set(presenter, 8, 0, 0, false, Clock::now());
        spare(presenter, 8);
        const Peer::State stepped = Peer::Get(presenter);
        Check(stepped.lead == 7 && stepped.probe, name + ": frames to spare step the lead down, judged (" +
                                                      LeadStateText(stepped) + ")");
        pair(presenter, 1);
        const Peer::State waited = Peer::Get(presenter);
        Check(waited.lead == 7 && waited.ring_downs == 0 && waited.ceiling == 0 && waited.probe,
              name + ": no lowering while it is judged (" + LeadStateText(waited) + ")");
        std::this_thread::sleep_for(510ms);
        Peer::Frame(presenter, false);
        const Peer::State held = Peer::Get(presenter);
        Check(held.floor == 7 && !held.probe && held.ring_downs == 0,
              name + ": the step down held (" + LeadStateText(held) + ")");
        pair(presenter, 3);
        const Peer::State after = Peer::Get(presenter);
        Check(after.lead == 6 && after.ceiling == 6 && after.ring_downs == 1,
              name + ": ...and the next ring-short pair lowers it (" + LeadStateText(after) + ")");
    }
    for (const bool fails : {true, false}) {
        const std::string name = std::string("ring ceiling as the policy's probe") + (fails ? ", undone" : ", held");
        FrameGenPresenter presenter;
        Peer::Prepare(presenter, policy);
        Peer::Set(presenter, 8, 0, 0, false, Clock::now() - 1000ms);
        pair(presenter, 1);
        const Peer::State lowered = Peer::Get(presenter);
        Check(lowered.lead == 7 && lowered.ceiling == 7 && lowered.ring_probe,
              name + ": lowered as the calm probe that was due (" + LeadStateText(lowered) + ")");
        Peer::Frame(presenter, false); // the probe's first frames are not judged
        Peer::Frame(presenter, false);
        if (fails) {
            Peer::Frame(presenter, true);
            Peer::Frame(presenter, true);
            const Peer::State hitch = Peer::Get(presenter);
            Check(hitch.lead == 7 && hitch.ring_probe && hitch.floor == 0,
                  name + ": a lone hitch leaves it (" + LeadStateText(hitch) + ")");
            std::this_thread::sleep_for(60ms);
            Peer::Frame(presenter, true);
            const Peer::State undone = Peer::Get(presenter);
            Check(undone.lead == 8 && undone.ceiling == 0 && undone.ring_undone == 1 && !undone.probe,
                  name + ": a second late event undoes it (" + LeadStateText(undone) + ")");
            Check(undone.floor == 8 && undone.proven == 8 && undone.floor_failed && undone.probes_failed == 0,
                  name + ": ...as the policy's probe failed, not counted as one (" + LeadStateText(undone) + ")");
        } else {
            std::this_thread::sleep_for(510ms);
            Peer::Frame(presenter, false);
            const Peer::State held = Peer::Get(presenter);
            Check(held.lead == 7 && held.ceiling == 7 && !held.probe && held.floor == 7 && held.proven == 7,
                  name + ": held, 7 is the lowest lead known to hold (" + LeadStateText(held) + ")");
        }
    }
    {
        const std::string name = "ring ceiling after a failed step down";
        FrameGenPresenter presenter;
        Peer::Prepare(presenter, policy);
        Peer::Set(presenter, 8, 0, 0, false, Clock::now());
        spare(presenter, 8);
        Peer::Frame(presenter, false); // not judged
        Peer::Frame(presenter, false);
        Peer::Frame(presenter, true);
        Peer::Frame(presenter, true);
        const Peer::State failed = Peer::Get(presenter);
        Check(failed.lead == 8 && failed.floor == 8 && failed.downs_undone == 1 && failed.needed == 0,
              name + ": a hitch undid the step down, 8 the lowest lead known to hold (" + LeadStateText(failed) +
                  ")");
        pair(presenter, 1);
        const Peer::State lowered = Peer::Get(presenter);
        Check(lowered.lead == 7 && lowered.ceiling == 7 && lowered.ring_downs == 1 && lowered.ring_held == 0,
              name + ": the ceiling is still lowered (" + LeadStateText(lowered) + ")");
    }
}

// A lowering judged and held that the game's lateness shows too low (its
// capture moved later since), frame by frame (FrameGenLeadTestPeer, the
// windows of TestLeadCeilingProbeAndTrial; the ceiling's clock moved on with
// Peer::Age): late in bursts of two or three frames, each burst one event.
// - A second burst within event_window raises it once its retry wait
//   (explore_after, 700 ms) has run out, on that burst's first late frame.
//   Each burst's second late frame steps the policy up at the ceiling and
//   clears its history, so the next burst's first counts one late frame:
//   left to the policy's step up, the second event was never seen and the
//   ceiling stayed, nothing refused.
// - Before the wait has run out it is refused (counted), the lead staying;
//   a third burst within event_window of the second, after it, raises.
// - A lone burst, or bursts further apart than event_window (a hitch no lead
//   cures: Pierpaolo's stalls, TestLeadCeilingActsThroughHitches), raises
//   nothing.
void TestLeadCeilingRaisesOnBursts() {
    using Peer = FrameGenLeadTestPeer;
    using Clock = std::chrono::steady_clock;
    FrameGenLeadPolicy policy;
    policy.probe_after = 1000ms;
    policy.judge = 500ms;
    policy.explore_after = 700ms;
    policy.explore_max = 1400ms;
    policy.hitch_span = 40ms;
    policy.event_window = 400ms;
    policy.ring_ceiling = true;
    Check(!policy.hitch_events, "ring ceiling bursts: frame by frame is the policy's default");
    const auto burst = [](FrameGenPresenter& presenter, int frames) {
        for (int i = 0; i < frames; ++i) Peer::Frame(presenter, true);
    };
    // Lowered from 8 to 7 as a trial of its own (the policy's probe 300 ms
    // off), 8 the lowest lead known to hold.
    const auto lower = [&](FrameGenPresenter& presenter, const std::string& name) {
        Peer::Prepare(presenter, policy);
        Peer::Set(presenter, 8, 8, 8, false, Clock::now() - 400ms);
        Peer::RingShort(presenter, 1);
        Peer::RingShort(presenter, 2);
        const Peer::State lowered = Peer::Get(presenter);
        Check(lowered.lead == 7 && lowered.ceiling == 7 && lowered.ring_downs == 1 && !lowered.probe,
              name + ": lowered to 7 (" + LeadStateText(lowered) + ")");
    };
    {
        const std::string name = "ring ceiling bursts, raised";
        FrameGenPresenter presenter;
        lower(presenter, name);
        Peer::Age(presenter, 800ms); // judged and held, the retry wait run out
        burst(presenter, 2);
        const Peer::State first = Peer::Get(presenter);
        Check(first.lead == 7 && first.ceiling == 7 && first.ring_raises == 0 && first.ring_refused == 0,
              name + ": a lone burst leaves it (" + LeadStateText(first) + ")");
        Peer::Age(presenter, 100ms);
        Peer::Frame(presenter, true);
        const Peer::State raised = Peer::Get(presenter);
        Check(raised.lead == 8 && raised.ceiling == 0 && raised.ring_raises == 1 && raised.ring_undone == 0,
              name + ": a second burst within event_window raises it on its first late frame (" +
                  LeadStateText(raised) + ")");
        burst(presenter, 2);
        const Peer::State after = Peer::Get(presenter);
        Check(after.lead == 8 && after.ring_raises == 1 && after.ring_refused == 0,
              name + ": ...once (" + LeadStateText(after) + ")");
    }
    {
        const std::string name = "ring ceiling bursts, apart";
        FrameGenPresenter presenter;
        lower(presenter, name);
        Peer::Age(presenter, 800ms);
        for (int i = 0; i < 4; ++i) {
            burst(presenter, 3);
            Peer::Age(presenter, 500ms); // past event_window
        }
        const Peer::State apart = Peer::Get(presenter);
        Check(apart.lead == 7 && apart.ceiling == 7 && apart.ring_raises == 0 && apart.ring_refused == 0 &&
                  apart.ring_undone == 0,
              name + ": bursts further apart than event_window raise nothing (" + LeadStateText(apart) + ")");
    }
    {
        const std::string name = "ring ceiling bursts, refused";
        FrameGenPresenter presenter;
        lower(presenter, name);
        Peer::Age(presenter, 550ms); // judged and held, 150 ms of the retry wait left
        burst(presenter, 2);
        Peer::Age(presenter, 60ms);
        burst(presenter, 3);
        const Peer::State refused = Peer::Get(presenter);
        Check(refused.lead == 7 && refused.ceiling == 7 && refused.ring_raises == 0 && refused.ring_refused == 1 &&
                  refused.ring_undone == 0,
              name + ": a second burst before the retry wait has run out is refused, counted once (" +
                  LeadStateText(refused) + ")");
        Peer::Age(presenter, 200ms);
        Peer::Frame(presenter, true);
        const Peer::State raised = Peer::Get(presenter);
        Check(raised.lead == 8 && raised.ceiling == 0 && raised.ring_raises == 1 && raised.ring_refused == 1,
              name + ": ...a third within event_window of it, after the wait, raises it (" + LeadStateText(raised) +
                  ")");
    }
}


namespace depthxr {
// Fake-backend telemetry sequences on a deterministic clock. The production
// entry is Generate's real-frame boundary, under the same presenter mutex;
// these tests advance that boundary without wall-clock sleeps or GPU work.
class FrameGenFlowTestPeer {
  public:
    using Clock = std::chrono::steady_clock;
    struct State {
        bool hardware{false};
        bool probing{false};
        std::uint32_t bad{0};
        std::chrono::milliseconds backoff{};
        Clock::time_point probe_due{};
        std::uint64_t fallbacks{0};
        std::uint64_t probes{0};
        std::uint64_t switches{0};
        std::string reason;
    };
    static void Prepare(FrameGenPresenter& p, Clock::time_point now) {
        std::scoped_lock lock(p.mutex_);
        p.settings_.synthesis_mode = FrameGenSynthesisMode::kInterpolate;
        p.settings_.motion_estimation = FrameGenMotionEstimation::kHardware;
        p.settings_.multiplier = FrameGenMultiplier::kDynamic;
        p.settings_.interpolate_flow = FrameGenInterpolateFlow::kAuto;
        p.interpolate_flow_available_ = true;
        p.UpdateInterpolateFlowLocked(now, FrameGenSynthesisMode::kInterpolate, true);
    }
    static bool Feed(FrameGenPresenter& p, Clock::time_point now, std::uint64_t generated = 1000,
                     std::uint64_t stale = 0, std::uint64_t unready = 0, std::uint64_t timed = 100,
                     std::uint64_t late = 0, bool auto_probe = false, bool dynamic_probe = false,
                     std::optional<std::uint64_t> motion_outputs = std::nullopt, std::uint64_t unmeasured = 0,
                     std::optional<std::uint64_t> late_own = std::nullopt) {
        std::scoped_lock lock(p.mutex_);
        p.totals_.generated_distinct += generated;
        p.totals_.stale_motion += stale;
        p.totals_.motion_outputs += motion_outputs.value_or(std::max(generated, stale));
        p.totals_.unready += unready;
        p.totals_.unmeasured += unmeasured;
        p.totals_.hardware_timed += timed;
        p.totals_.hardware_late += late;
        p.totals_.hardware_lag_ns += late * 2'000'000;
        // Late hardware analyses are the flow's own unless told otherwise.
        p.totals_.hardware_late_own += late_own.value_or(late);
        p.totals_.hardware_lag_own_ns += late_own.value_or(late) * 2'000'000;
        p.probing_ = auto_probe;
        p.dynamic_probing_ = dynamic_probe;
        return p.UpdateInterpolateFlowLocked(now, FrameGenSynthesisMode::kInterpolate, true);
    }
    static void Select(FrameGenPresenter& p, FrameGenInterpolateFlow mode) {
        std::scoped_lock lock(p.mutex_);
        p.settings_.interpolate_flow = mode;
    }
    // VECTORXR_FRAMEGEN_FLOW_FALLBACK=legacy, as Start reads it.
    static void Legacy(FrameGenPresenter& p, bool legacy) {
        std::scoped_lock lock(p.mutex_);
        p.interpolate_flow_legacy_ = legacy;
    }
    static void Policy(FrameGenPresenter& p, const FrameGenInterpolateFlowPolicy& policy) {
        std::scoped_lock lock(p.mutex_);
        p.interpolate_flow_policy_ = policy;
    }
    static std::pair<std::uint64_t, std::uint64_t> HardwareOwnTimings(FrameGenPresenter& p) {
        std::scoped_lock lock(p.mutex_);
        return {p.totals_.hardware_late, p.totals_.hardware_late_own};
    }
    // One analysis of a frame captured `captured` before its generated frame
    // was due, hardware flow ending `hardware_lag` after it.
    static void CaptureTiming(FrameGenPresenter& p, Clock::time_point now, std::chrono::milliseconds captured,
                              std::chrono::milliseconds hardware_lag) {
        std::scoped_lock lock(p.mutex_);
        FrameGenPresenter::PendingFrame frame;
        frame.real_due = now - 10ms;
        frame.generated_due = now;
        FrameGenAnalysisTiming timing;
        timing.submission = 100 + p.totals_.analyses_timed;
        timing.capture_end = now - captured;
        timing.start = timing.capture_end;
        timing.hardware_start = timing.capture_end;
        timing.hardware_end = now + hardware_lag;
        timing.end = timing.hardware_end;
        p.NoteGpuTimingLocked(timing.submission, frame, std::nullopt, {timing}, {}, true);
    }
    static void Pause(FrameGenPresenter& p) {
        std::scoped_lock lock(p.mutex_);
        ++p.totals_.pauses;
    }
    static void Available(FrameGenPresenter& p, bool available) {
        std::scoped_lock lock(p.mutex_);
        p.interpolate_flow_available_ = available;
    }
    static bool OtherMode(FrameGenPresenter& p, Clock::time_point now) {
        std::scoped_lock lock(p.mutex_);
        return p.UpdateInterpolateFlowLocked(now, FrameGenSynthesisMode::kExtrapolate, true);
    }
    static void Timing(FrameGenPresenter& p, Clock::time_point now, std::chrono::milliseconds hardware_lag,
                       std::chrono::milliseconds shader_lag, bool hardware) {
        std::scoped_lock lock(p.mutex_);
        FrameGenPresenter::PendingFrame frame;
        frame.real_due = now - 10ms;
        frame.generated_due = now;
        FrameGenAnalysisTiming timing;
        timing.submission = 100 + p.totals_.analyses_timed;
        timing.capture_end = now - 5ms;
        timing.start = now - 5ms;
        timing.hardware_start = now - 4ms;
        timing.hardware_end = now + hardware_lag;
        timing.end = timing.hardware_end + shader_lag;
        p.NoteGpuTimingLocked(timing.submission, frame, std::nullopt, {timing}, {}, hardware);
    }
    static std::pair<std::uint64_t, std::uint64_t> HardwareTimings(FrameGenPresenter& p) {
        std::scoped_lock lock(p.mutex_);
        return {p.totals_.hardware_timed, p.totals_.hardware_late};
    }
    static std::pair<std::uint64_t, std::uint64_t> MotionOutputs(FrameGenPresenter& p) {
        std::scoped_lock lock(p.mutex_);
        return {p.totals_.stale_motion, p.totals_.motion_outputs};
    }
    static void Delay(FrameGenPresenter& p, std::chrono::milliseconds delay,
                      std::chrono::milliseconds duration, Clock::time_point session_started) {
        std::scoped_lock lock(p.mutex_);
        p.interpolate_flow_delay_ = delay;
        p.interpolate_flow_delay_for_ = duration;
        p.interpolate_flow_delay_started_.reset();
        p.started_at_ = session_started;
    }
    static Clock::time_point DelayUntil(FrameGenPresenter& p, Clock::time_point now,
                                       FrameGenSynthesisMode mode, bool hardware) {
        std::scoped_lock lock(p.mutex_);
        return p.InterpolateFlowDelayUntilLocked(now, mode, hardware);
    }
    // The frames waited inline and not yet ended.
    static std::size_t OpenFrames(FrameGenPresenter& p) {
        std::scoped_lock lock(p.mutex_);
        return p.frames_.size();
    }
    static State Get(FrameGenPresenter& p) {
        std::scoped_lock lock(p.mutex_);
        return {p.interpolate_flow_hardware_, p.interpolate_flow_probing_, p.interpolate_flow_bad_windows_,
                p.interpolate_flow_backoff_, p.interpolate_flow_probe_due_, p.interpolate_flow_fallbacks_,
                p.interpolate_flow_probes_, p.interpolate_flow_switches_, p.interpolate_flow_reason_};
    }
};
} // namespace depthxr

void TestInterpolateFlowCounterWindows() {
    using Peer = FrameGenFlowTestPeer;
    const auto zero = TimePoint{} + 1s;
    // The flown healthy case and the exact threshold stay on hardware.
    FrameGenPresenter healthy;
    Peer::Prepare(healthy, zero);
    Check(Peer::Feed(healthy, zero + 10s, 1000, 15, 0, 100, 2), "flow: healthy hardware stays");
    Check(Peer::Feed(healthy, zero + 20s, 1000, 50, 0, 100, 25), "flow: thresholds are strict");
    Check(Peer::Get(healthy).fallbacks == 0, "flow: healthy/threshold windows have no fallback");
    // Submission distinctness and successful output writes are different
    // populations: five stale writes out of100 outputs is exactly5%, even
    // when only90 generated frames were distinct at submission.
    FrameGenPresenter repeated;
    Peer::Prepare(repeated, zero);
    Check(Peer::Feed(repeated, zero + 10s, 90, 5, 0, 100, 0, false, false, 100),
          "flow: marginal5/100 output share stays despite90 distinct frames");
    Check(Peer::Feed(repeated, zero + 20s, 90, 5, 0, 100, 0, false, false, 100) &&
              Peer::Get(repeated).fallbacks == 0,
          "flow: repeated writes do not inflate the stale share past5%");
    FrameGenPresenter safety_copies;
    Peer::Prepare(safety_copies, zero);
    Check(Peer::Feed(safety_copies, zero + 10s, 0, 40, 0, 0, 0, false, false, 40),
          "flow: first all-safety-copy window stays");
    Check(!Peer::Feed(safety_copies, zero + 20s, 0, 40, 0, 0, 0, false, false, 40) &&
              Peer::Get(safety_copies).reason.find("100.0% of motion outputs (40/40)") != std::string::npos,
          "flow: safety copies with no distinct generation produce a bounded100% share");

    FrameGenPresenter stale;
    Peer::Prepare(stale, zero);
    Check(Peer::Feed(stale, zero + 10s, 1000, 60), "flow: one bad stale window is a hitch");
    Check(Peer::Get(stale).bad == 1, "flow: first stale window counted");
    Check(Peer::Feed(stale, zero + 20s), "flow: good stale window resets the streak");
    Check(Peer::Get(stale).bad == 0, "flow: the streak reset");
    Check(Peer::Feed(stale, zero + 30s, 1000, 60), "flow: new first stale window stays");
    Check(!Peer::Feed(stale, zero + 40s, 1000, 60), "flow: two stale windows fall back");
    Check(Peer::Get(stale).reason.find("stale motion") != std::string::npos,
          "flow: fallback explains stale motion");

    // Motion not measured in time is the flow's own lateness.
    FrameGenPresenter unready;
    Peer::Prepare(unready, zero);
    Check(Peer::Feed(unready, zero + 10s, 1000, 0, 0, 100, 0, false, false, std::nullopt, 4),
          "flow: first unmeasured window stays");
    Check(!Peer::Feed(unready, zero + 20s, 1000, 0, 0, 100, 0, false, false, std::nullopt, 4),
          "flow: 12 unmeasured per30s twice falls back");
    Check(Peer::Get(unready).reason.find("motion not measured in time") != std::string::npos,
          "flow: unmeasured reason (" + Peer::Get(unready).reason + ")");

    // A real frame not captured yet is the game's frame still on the GPU:
    // a GPU-bound game below about 44 fps has 20 to 50 such refreshes per
    // 30 s on either flow (DCS, 2026-11-20). They keep hardware flow.
    FrameGenPresenter uncaptured;
    Peer::Prepare(uncaptured, zero);
    for (int i = 1; i <= 6; ++i) {
        Check(Peer::Feed(uncaptured, zero + i * 10s, 1000, 0, 15), "flow: uncaptured window keeps hardware");
    }
    Check(Peer::Get(uncaptured).fallbacks == 0 && Peer::Get(uncaptured).bad == 0,
          "flow: 45 uncaptured per 30 s never falls back");
    // VECTORXR_FRAMEGEN_FLOW_FALLBACK=legacy: as before.
    FrameGenPresenter legacy;
    Peer::Prepare(legacy, zero);
    Peer::Legacy(legacy, true);
    Check(Peer::Feed(legacy, zero + 10s, 1000, 0, 4), "flow legacy: first unready window stays");
    Check(!Peer::Feed(legacy, zero + 20s, 1000, 0, 4), "flow legacy: 12 unready per30s twice falls back");
    Check(Peer::Get(legacy).reason.find("unready ") == 0 ||
              Peer::Get(legacy).reason.find("auto fallback: unready") != std::string::npos,
          "flow legacy: unready reason (" + Peer::Get(legacy).reason + ")");

    FrameGenPresenter lag;
    Peer::Prepare(lag, zero);
    Check(Peer::Feed(lag, zero + 10s, 1000, 0, 0, 100, 30), "flow: first hardware-late window stays");
    Check(!Peer::Feed(lag, zero + 20s, 1000, 0, 0, 100, 30), "flow: two hardware-late windows fall back");
    Check(Peer::Get(lag).reason.find("first in-between deadline") != std::string::npos,
          "flow: hardware lag names the deadline");

    // A shader pass finishing late after timely hardware is not hardware
    // lateness, nor are hardware-like fake stamps from a shader analysis.
    FrameGenPresenter timing;
    Peer::Timing(timing, zero, -2ms, 20ms, true);
    Peer::Timing(timing, zero + 1s, 2ms, 0ms, true);
    Peer::Timing(timing, zero + 2s, 20ms, 0ms, false);
    Check(Peer::HardwareTimings(timing) == std::pair<std::uint64_t, std::uint64_t>{2, 1},
          "flow: lag is attributed to hardware completion only");

    // Late hardware of a frame captured with time to spare is the flow's; of
    // one captured too late for any flow (past capture_allowance), not.
    FrameGenPresenter own;
    Peer::CaptureTiming(own, zero, 5ms, 3ms);     // captured 5 ms ahead, hardware 3 ms late: its own
    Peer::CaptureTiming(own, zero + 1s, 0ms, 3ms); // captured at the deadline: the game's
    Peer::CaptureTiming(own, zero + 2s, -4ms, 3ms); // captured after it: the game's
    Peer::CaptureTiming(own, zero + 3s, 5ms, -1ms); // in time
    Check(Peer::HardwareOwnTimings(own) == std::pair<std::uint64_t, std::uint64_t>{3, 1},
          "flow: late hardware of late captures is not the flow's own (" +
              std::to_string(Peer::HardwareOwnTimings(own).first) + " late, " +
              std::to_string(Peer::HardwareOwnTimings(own).second) + " own)");
    // Only own lateness falls back; legacy counts all of it.
    for (const bool legacy_rule : {false, true}) {
        FrameGenPresenter late_capture;
        Peer::Prepare(late_capture, zero);
        Peer::Legacy(late_capture, legacy_rule);
        Peer::Feed(late_capture, zero + 10s, 1000, 0, 0, 100, 40, false, false, std::nullopt, 0, 5);
        Peer::Feed(late_capture, zero + 20s, 1000, 0, 0, 100, 40, false, false, std::nullopt, 0, 5);
        Check(Peer::Get(late_capture).hardware == !legacy_rule,
              std::string("flow: 40% late of which 5% own ") + (legacy_rule ? "falls back (legacy)" : "stays"));
    }
}

void TestInterpolateFlowRecoveryBackoff() {
    using Peer = FrameGenFlowTestPeer;
    const auto zero = TimePoint{} + 1s;
    FrameGenPresenter p;
    Peer::Prepare(p, zero);
    Peer::Feed(p, zero + 10s, 1000, 60);
    Peer::Feed(p, zero + 20s, 1000, 60);
    Check(!Peer::Get(p).hardware && Peer::Get(p).probe_due == zero + 80s, "flow: shader holds 60s");
    Check(!Peer::Feed(p, zero + 79s), "flow: no early hardware probe");
    Check(Peer::Feed(p, zero + 80s) && Peer::Get(p).probing, "flow: hardware probe at 60s");
    // A probe uses its own complete window, not counters accumulated on
    // shader or before switching, and sparse good evidence cannot recover.
    Check(Peer::Feed(p, zero + 89s, 1000, 60) && Peer::Get(p).probing, "flow: probe waits full10s");
    Check(!Peer::Feed(p, zero + 90s, 0, 0, 0, 0), "flow: failed probe returns to shader");
    Check(Peer::Get(p).backoff == 120s && Peer::Get(p).probe_due == zero + 210s,
          "flow: failed probe backs off2min");
    Peer::Feed(p, zero + 210s);
    Peer::Feed(p, zero + 220s, 1000, 60);
    Check(!Peer::Get(p).hardware && Peer::Get(p).backoff == 240s, "flow: next failure backs off4min");
    Peer::Feed(p, zero + 460s);
    Peer::Feed(p, zero + 470s, 1000, 60);
    Check(!Peer::Get(p).hardware && Peer::Get(p).backoff == 480s, "flow: next failure backs off8min");
    Peer::Feed(p, zero + 950s);
    Peer::Feed(p, zero + 960s, 1000, 60);
    Check(Peer::Get(p).backoff == 480s, "flow: backoff caps at8min");
    Peer::Feed(p, zero + 1440s);
    Peer::Feed(p, zero + 1450s, 1, 0, 0, 1);
    Check(Peer::Get(p).hardware && Peer::Get(p).probing, "flow: sparse probe evidence does not recover");
    Peer::Feed(p, zero + 1460s);
    Check(Peer::Get(p).hardware && !Peer::Get(p).probing && Peer::Get(p).backoff == 60s,
          "flow: healthy probe recovers and resets backoff");
    Check(Peer::Get(p).fallbacks == 5 && Peer::Get(p).probes == 5, "flow: every fallback and probe counted");
}

void TestInterpolateFlowProbeIsolation() {
    using Peer = FrameGenFlowTestPeer;
    const auto zero = TimePoint{} + 1s;
    for (const bool dynamic_probe : {false, true}) {
        FrameGenPresenter p;
        Peer::Prepare(p, zero);
        Peer::Feed(p, zero + 10s, 1000, 60);
        Check(Peer::Feed(p, zero + 20s, 1000, 60, 0, 100, 0, !dynamic_probe, dynamic_probe),
              "flow: no switch inside multiplier/standby probe");
        Check(Peer::Get(p).switches == 0 && Peer::Get(p).bad == 0, "flow: probe discards mixed window");
        Peer::Feed(p, zero + 30s, 1000, 60); // a new window begins
        Peer::Feed(p, zero + 40s, 1000, 60);
        Check(!Peer::Feed(p, zero + 50s, 1000, 60), "flow: fallback resumes after two new windows");
        Check(!Peer::Feed(p, zero + 110s, 1000, 0, 0, 100, 0, !dynamic_probe, dynamic_probe),
              "flow: no recovery switch inside multiplier/standby probe");
        Check(Peer::Get(p).probes == 0, "flow: hardware probe waits until multiplier settled");
        Check(Peer::Feed(p, zero + 111s) && Peer::Get(p).probing, "flow: next real boundary starts hardware probe");
    }
    FrameGenPresenter setting;
    Peer::Prepare(setting, zero);
    Peer::Select(setting, FrameGenInterpolateFlow::kShader);
    Check(Peer::Feed(setting, zero + 1s, 0, 0, 0, 0, 0, true), "flow: live setting waits for Auto probe");
    Check(!Peer::Feed(setting, zero + 2s), "flow: live setting applies at next real boundary");

    FrameGenPresenter pause;
    Peer::Prepare(pause, zero);
    Peer::Feed(pause, zero + 10s, 1000, 60);
    Peer::Pause(pause);
    Check(Peer::Feed(pause, zero + 20s, 1000, 60) && Peer::Get(pause).bad == 0,
          "flow: a pause clears the failing streak and its evidence");
    Peer::Feed(pause, zero + 30s, 1000, 60);
    Peer::Feed(pause, zero + 40s, 1000, 60);
    Check(!Peer::Get(pause).hardware, "flow: post-pause bad windows still trigger");
    Check(Peer::OtherMode(pause, zero + 45s), "flow: Extrapolate keeps the selected hardware");
    Check(Peer::Feed(pause, zero + 50s) && !Peer::Get(pause).probing,
          "flow: returning to Interpolate judges a new context");

    FrameGenPresenter reset;
    Peer::Prepare(reset, zero);
    Peer::Feed(reset, zero + 10s, 1000, 60);
    Peer::Feed(reset, zero + 20s, 1000, 60);
    Check(reset.ResetFrames(), "flow: frame reset succeeds");
    Check(Peer::Feed(reset, zero + 25s) && !Peer::Get(reset).probing && Peer::Get(reset).bad == 0,
          "flow: frame reset starts a new hardware context");

    FrameGenPresenter paused_probe;
    Peer::Prepare(paused_probe, zero);
    Peer::Feed(paused_probe, zero + 10s, 1000, 60);
    Peer::Feed(paused_probe, zero + 20s, 1000, 60);
    Peer::Feed(paused_probe, zero + 80s);
    Peer::Pause(paused_probe);
    Peer::Feed(paused_probe, zero + 85s);
    Peer::Feed(paused_probe, zero + 90s);
    Check(Peer::Get(paused_probe).probing, "flow: a pause restarts the full probe window");
    Peer::Feed(paused_probe, zero + 95s);
    Check(!Peer::Get(paused_probe).probing, "flow: full healthy post-pause window recovers");

    for (const FrameGenInterpolateFlow mode : {FrameGenInterpolateFlow::kAuto, FrameGenInterpolateFlow::kHardware}) {
        FrameGenPresenter unsupported;
        Peer::Prepare(unsupported, zero);
        Peer::Select(unsupported, mode);
        Peer::Available(unsupported, false);
        Check(!Peer::Feed(unsupported, zero + 10s), "flow: unsupported GPU stays shader");
        Check(!Peer::Feed(unsupported, zero + 1000s) && Peer::Get(unsupported).probes == 0,
              "flow: unsupported GPU never probes hardware");
    }
}

void TestInterpolateFlowDelayStartsAtHardware() {
    using Peer = FrameGenFlowTestPeer;
    const auto zero = TimePoint{} + 1s;
    FrameGenPresenter presenter;
    Peer::Delay(presenter, 100ms, 3500ms, zero);
    const auto interpolate = FrameGenSynthesisMode::kInterpolate;
    const auto extrapolate = FrameGenSynthesisMode::kExtrapolate;
    // Slow driver/backend setup and time spent in other modes do not use
    // up a finite hardware readiness experiment before it can run.
    Check(Peer::DelayUntil(presenter, zero + 10s, interpolate, false) == TimePoint{},
          "flow delay anchor: shader prelude is inert");
    Check(Peer::DelayUntil(presenter, zero + 20s, extrapolate, true) == TimePoint{},
          "flow delay anchor: hardware Extrapolate prelude is inert");
    const auto first = zero + 30s;
    Check(Peer::DelayUntil(presenter, first, interpolate, true) == first + 100ms,
          "flow delay anchor: first hardware analysis starts experiment after setup");
    Check(Peer::DelayUntil(presenter, first + 3499ms, interpolate, true) == first + 3599ms,
          "flow delay anchor: final in-window analysis is delayed");
    Check(Peer::DelayUntil(presenter, first + 3500ms, interpolate, true) == TimePoint{},
          "flow delay anchor: exact expiry accepts normally");
    Check(Peer::DelayUntil(presenter, first + 60s, interpolate, true) == TimePoint{},
          "flow delay anchor: recovery probe cannot re-arm experiment");
    Check(presenter.ResetFrames(), "flow delay anchor: frame reset succeeds");
    Check(Peer::DelayUntil(presenter, first + 70s, interpolate, true) == TimePoint{},
          "flow delay anchor: frame reset cannot re-arm finite experiment");
}

// The exact research acceptance-delay path against the fake GPU/runtime:
// hardware work completes normally, fallback and a healthy probe happen,
// no unsafe synthesis is issued, and the session is never recreated.
void TestInterpolateFlowAcceptanceDelay() {
    const auto saved = [](const char* name) {
        const char* value = std::getenv(name);
        return value ? std::string(value) : std::string();
    };
    const std::string old_delay = saved("VECTORXR_FRAMEGEN_INTERPOLATE_DELAY_MS");
    const std::string old_for = saved("VECTORXR_FRAMEGEN_INTERPOLATE_DELAY_FOR_MS");
    const std::string old_force = saved("VECTORXR_FRAMEGEN_INTERPOLATE_HARDWARE");
    _putenv_s("VECTORXR_FRAMEGEN_INTERPOLATE_HARDWARE", "");
    _putenv_s("VECTORXR_FRAMEGEN_INTERPOLATE_DELAY_MS", "100");
    _putenv_s("VECTORXR_FRAMEGEN_INTERPOLATE_DELAY_FOR_MS", "1000");
    FrameGenPresenter presenter;
    GpuLog gpu;
    gpu.ofa = 1ms;
    Runtime runtime;
    runtime.paced = true;
    std::unique_ptr<App> owned;
    App* app = nullptr;
    SessionLog log("interpolate-flow-delay");
    StartJit(presenter, gpu, FrameGenSynthesisMode::kInterpolate, FrameGenMultiplier::k2, app, runtime, owned,
             log.logger.get());
    _putenv_s("VECTORXR_FRAMEGEN_INTERPOLATE_DELAY_MS", old_delay.c_str());
    _putenv_s("VECTORXR_FRAMEGEN_INTERPOLATE_DELAY_FOR_MS", old_for.c_str());
    _putenv_s("VECTORXR_FRAMEGEN_INTERPOLATE_HARDWARE", old_force.c_str());
    FrameGenResolvedSettings settings;
    settings.enabled = true;
    settings.multiplier = FrameGenMultiplier::k2;
    settings.motion_estimation = FrameGenMotionEstimation::kHardware;
    presenter.Configure(settings);
    FrameGenInterpolateFlowPolicy policy;
    policy.window = 150ms;
    policy.shader_hold = 400ms;
    policy.probe = 250ms;
    policy.hold_max = 1600ms;
    policy.min_generated = 3;
    policy.min_hardware_samples = 3;
    policy.hardware_late_share = 2.0; // this test isolates readiness, not timing
    presenter.SetInterpolateFlowPolicy(policy);
    for (int i = 0; i < 3; ++i) app->Frame();
    RunWork(*app, 3500ms, {3ms}, [&](const XrFrameState&) {
        const auto status = presenter.Status();
        return status.interpolate_flow_fallbacks > 0 && status.interpolate_flow_probes > 0 &&
               status.interpolate_flow_active == "hardware" && !status.interpolate_flow_probing &&
               status.interpolate_flow_reason.find("recovered") != std::string::npos;
    });
    const auto status = presenter.Status();
    Check(status.interpolate_flow_fallbacks > 0 && status.interpolate_flow_probes > 0,
          "flow delay: real readiness counters trigger fallback and a probe");
    Check(status.interpolate_flow_active == "hardware" && !status.interpolate_flow_probing &&
              status.interpolate_flow_reason.find("recovered") != std::string::npos,
          "flow delay: expired delay recovers hardware (" + status.interpolate_flow_reason + ")");
    Check(gpu.unmeasured_moves == 0 && gpu.uncaptured_writes == 0,
          "flow delay: synthesis never uses unfinished motion or uncaptured images");
    const auto [stale_outputs, motion_outputs] = FrameGenFlowTestPeer::MotionOutputs(presenter);
    Check(motion_outputs > 0 && stale_outputs <= motion_outputs,
          "flow delay: actual successful synthesis pairs stale outputs with their denominator (" +
              std::to_string(stale_outputs) + "/" + std::to_string(motion_outputs) + ")");
    Check(!runtime.ordering_violation && !g_release_violation, "flow delay: calls stayed ordered");
    presenter.Stop();
    Check(log.Lines("Interpolate flow switch:").size() >= 2 &&
              log.Lines("Interpolate flow probe recovered:").size() == 1,
          "flow delay: switches and recovery are logged with reasons");
}

// The session ends on another thread while a game's wait is inside the
// runtime's. The wait returns the runtime's frame state as it is, and the
// stopped presenter stays as Stop left it: off, with no frame open for the
// next session to find.
void TestStopDuringRuntimeWait() {
    FrameGenPresenter presenter;
    GpuLog gpu;
    Runtime runtime;
    StartPresenter(presenter, gpu, FrameGenSynthesisMode::kInterpolate);
    App app(presenter, runtime);
    for (int i = 0; i < 5; ++i) app.Frame();
    Check(presenter.Status().state == FrameGenState::kActive, "stop in wait: engaged before it");
    runtime.wait_sleep_ms = 300;
    XrFrameState state{XR_TYPE_FRAME_STATE};
    std::thread waiter([&] { state = app.Wait(); });
    std::this_thread::sleep_for(60ms); // the wait is inside the runtime's
    presenter.Stop();
    waiter.join();
    runtime.wait_sleep_ms = 0;
    Check(state.predictedDisplayPeriod == runtime.period, "stop in wait: the game gets the runtime's own period");
    Check(presenter.Status().state == FrameGenState::kOff, "stop in wait: the stopped presenter stays off");
    Check(FrameGenFlowTestPeer::OpenFrames(presenter) == 0, "stop in wait: no frame is kept for the next session");
}

// --group <name> runs one group of the tests below (GROUP marks where each
// begins), so CTest can run the groups side by side; without it, all of them.
const char* g_group = nullptr;
bool g_group_active = true;
int g_tests_run = 0;
#define GROUP(name) (g_group_active = !g_group || std::string(g_group) == (name))

#define RUN(test)                                                                                \
    do {                                                                                         \
        const char* only = std::getenv("FG_TEST_ONLY");                                          \
        if (!g_group_active) break;                                                              \
        if (only && std::string(#test).find(only) == std::string::npos) break;                   \
        std::cerr << #test << (g_jit ? " (just in time)" : "") << std::endl;                     \
        ++g_tests_run;                                                                           \
        const auto run_started = std::chrono::steady_clock::now();                               \
        test();                                                                                  \
        std::cerr << "  " #test " took "                                                         \
                  << std::chrono::duration<double>(std::chrono::steady_clock::now() - run_started).count() \
                  << " s" << std::endl;                                                          \
    } while (0)

// Dynamic stand-by and its benefit guard, GPU-aware pacing, pauses and
// telemetry.
void RunPolicyTests() {
    GROUP("policy");
    for (const bool jit : {false, true}) {
        g_jit = jit;
        RUN(TestCaptureOnlyWhileArmed);
    }
    g_jit = false;
    RUN(TestJitCaptureVsMeasureLag);
    RUN(TestGpuAwarePacing);
    RUN(TestUncapturedAtOwnRefreshIsLate);
    RUN(TestDynamicPassThroughNearRefresh);
    RUN(TestDynamicEngagesBelow);
    RUN(TestTraceSwapchainCallsOnlyWhileCapturing);
    RUN(TestDynamicOwnRate);
    RUN(TestDynamicHysteresis);
    RUN(TestBenefitGuardBacksOff);
    RUN(TestBenefitGuardGameSlowedByEngaging);
    RUN(TestGpuPacingIgnoresPausedWindows);
    RUN(TestDynamicProbe);
    RUN(TestExtrapolateDuplicateTargetGuard);
    RUN(TestNoExtrapolationAcrossPauses);
    RUN(TestInterpolatePauseIsNotLate);
    RUN(TestLeadResetOnRestart);
    RUN(TestLeadStepsDownAfterHitches);
    RUN(TestLeadDoesNotFlap);
    GROUP("policy_late");
    RUN(TestLeadCeilingKeepsLeadTheRingHolds);
    RUN(TestLeadCeilingRespectsProvenLead);
    RUN(TestLeadCeilingResetsOnRestart);
    RUN(TestSkipIdenticalExactCopies);
    RUN(TestTelemetryWindows);
    RUN(TestDynamicSwitchStandby);
    RUN(TestGpuWaitKeepsCadence);
    RUN(TestExtrapolateMeasureLagIsOnTime);
    RUN(TestPauseAndLoadingDoNotStandDown);
    RUN(TestWinningEngagementStays);
    RUN(TestWinningEngagementSurvivesLateCaptures);
    RUN(TestInterpolateFlowCounterWindows);
    RUN(TestInterpolateFlowRecoveryBackoff);
    RUN(TestInterpolateFlowProbeIsolation);
    RUN(TestInterpolateFlowDelayStartsAtHardware);
    RUN(TestInterpolateFlowAcceptanceDelay);
    RUN(TestInterpolateOnShaders);
    RUN(TestInterpolateSourceFollowsLiveSwitch);
    RUN(TestDynamicToggleStandsBy);
    RUN(TestHitchesAreNotPauses);
    RUN(TestInterpolateMeasureLagIsOnTime);
    RUN(TestInterpolateLeadMakesRoomForAnalysis);
    RUN(TestBenefitGuardInterpolateMsfs);
    // Runtime halving, submission pacing and the refresh period (here, not
    // with the rest of their kind, to keep the two halves' times even).
    RUN(TestRuntimeHalvingStaysForSlowGame);
    RUN(TestLateSubmissionRecovers);
    RUN(TestEchoRuntimeLatePresenter);
    RUN(TestRefreshPeriodChanges);
    // The lead's ceiling against lateness at the lead below it.
    RUN(TestLeadCeilingGpuBoundTrade);
    RUN(TestLeadCeilingRetriesWhenLate);
}

// The policy tests in a second process of this executable, alongside the
// rest: CTest gives the executable one timeout, and each half runs one to
// two minutes against a paced runtime. The process is in a job that closes
// with this one, so a failure here ends it too. Null when it could not
// start.
HANDLE StartPolicyTests() {
    wchar_t path[MAX_PATH] = {};
    if (!GetModuleFileNameW(nullptr, path, MAX_PATH)) return nullptr;
    std::wstring command = L"\"" + std::wstring(path) + L"\" --policy-tests";
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    if (job) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits));
    }
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    startup.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
    startup.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE, CREATE_SUSPENDED, nullptr, nullptr, &startup,
                        &process)) {
        if (job) CloseHandle(job);
        return nullptr;
    }
    // The job handle stays open until this process ends.
    if (job) AssignProcessToJobObject(job, process.hProcess);
    ResumeThread(process.hThread);
    CloseHandle(process.hThread);
    return process.hProcess;
}

// FG_TEST_SERIAL=1 runs the policy tests after the rest, in this process:
// both halves assert wall-clock pacing, each with presenter threads at the
// highest priority, so side by side each is a load the other is judged
// under (serially, the run takes about twice as long).
int main(int argc, char** argv) {
    // An exception escaping a thread (the presenter's included) ends the run
    // with what it was, not a bare fail-fast.
    std::set_terminate([] {
        std::string what = "unknown";
        try {
            if (const auto exception = std::current_exception()) std::rethrow_exception(exception);
            what = "terminate without an exception";
        } catch (const std::exception& e) {
            what = e.what();
        } catch (...) {
        }
        std::cerr << "FAILED: terminate: " << what << std::endl;
        // Where: the frames' offsets in this exe (an exception escaping a
        // thread ends the run before unwinding, so the throw is among them).
        void* frames[48]{};
        const USHORT count = CaptureStackBackTrace(0, 48, frames, nullptr);
        const auto base = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
        std::cerr << "  thread " << GetCurrentThreadId() << ", exe base 0x" << std::hex << base << ", frames:";
        for (USHORT i = 0; i < count; ++i) {
            const auto address = reinterpret_cast<std::uintptr_t>(frames[i]);
            std::cerr << (address >= base ? " +0x" : " 0x") << (address >= base ? address - base : address);
        }
        std::cerr << std::dec << std::endl;
        std::_Exit(3);
    });
    // Research switches (framegen-research.txt) and capture requests are
    // read beside the tests, never from the user's VectorXR folder.
    {
        wchar_t exe_path[MAX_PATH]{};
        GetModuleFileNameW(nullptr, exe_path, MAX_PATH);
        const std::filesystem::path app_data =
            std::filesystem::path(exe_path).parent_path() / "framegen_presenter_tests_appdata";
        std::error_code ignored;
        std::filesystem::create_directories(app_data, ignored);
        _wputenv_s(L"LOCALAPPDATA", app_data.c_str());
        SetEnvironmentVariableW(L"LOCALAPPDATA", app_data.c_str());
    }
    if (argc > 1 && std::string(argv[1]) == "--policy-tests") {
        RunPolicyTests();
        return 0;
    }
    if (argc > 2 && std::string(argv[1]) == "--group") {
        // One group, in this process: of the tests below or of the policy
        // tests.
        g_group = argv[2];
    }
    const HANDLE policy = g_group || std::getenv("FG_TEST_SERIAL") ? nullptr : StartPolicyTests();
    GROUP("pacing");
    RUN(TestCompositionExtensions);
    RUN(TestCompositionUnsupportedChains);
    RUN(TestCompositionRefusalSurvivesRuntimeFailure);
    RUN(TestCompositionQuadUnsupportedChains);
    RUN(TestInterpolationPacing);
    RUN(TestBatchOutputReleaseRefusal);
    RUN(TestWorkingMemoryAskedOncePerSecond);
    RUN(TestExtrapolationPacing);
    RUN(TestTripleInterpolation);
    RUN(TestQuadExtrapolation);
    RUN(TestSubmissionSpacing);
    RUN(TestOutputsKeptAcrossMultipliers);
    RUN(TestEdgeFillMargins);
    RUN(TestEdgeFill);
    RUN(TestDepthCapture);
    RUN(TestEyePredictionSwitch);
    RUN(TestEngineMotionCensus);
    RUN(TestEngineMotionGates);
    RUN(TestEngineMotionCapture);
    RUN(TestEngineMotionBridge);
    RUN(TestEngineMotionObserve);
    RUN(TestEngineMotionAssist);
    RUN(TestEngineMotionLead);
    RUN(TestEngineMap);
    RUN(TestEngineVisibility);
    RUN(TestEngineDelta);
    RUN(TestResearchFileSessions);
    RUN(TestAutomaticMultiplier);
    RUN(TestThreadedExtrapolation);
    RUN(TestThreadedDynamic);
    RUN(TestDynamicFreesOutputsNearBudget);
    RUN(TestThreadedPipelinedApp);
    RUN(TestHorizonTelemetryFixed);
    RUN(TestDynamicHorizonJitterReported);
    RUN(TestSlowDynamicHorizonJitterReported);
    RUN(TestThreadedInterpolation);
    RUN(TestJitExtrapolation);
    RUN(TestStereoJitOutputReleasePause);
    RUN(TestJitEdgeFill);
    RUN(TestJitEyeShiftReported);
    RUN(TestEyeProbe);
    RUN(TestJitDynamicExtrapolation);
    RUN(TestJitStaleMotion);
    RUN(TestJitInterpolateCoversLateMotion);
    RUN(TestJitInterpolation);
    RUN(TestJitDynamicInterpolation);
    RUN(TestJitWaitsForNoGameFrame);
    RUN(TestJitDropsReplacedDepthAtStartup);
    RUN(TestJitModeSwitchRestarts);
    RUN(TestToggleOffReadsOff);
    RUN(TestToggleOffLogsNoEngagement);
    // The threaded presenter's lifecycle with frames written together, then
    // just in time.
    GROUP("lifecycle");
    for (const bool jit : {false, true}) {
        g_jit = jit;
        RUN(TestThreadedToggleAndReset);
        RUN(TestThreadedPipelinedDouble);
        RUN(TestThreadedDestroyedSwapchain);
        RUN(TestThreadedRuntimeFailureRecovers);
        RUN(TestTeardownPresenterHeldInSubmit);
        RUN(TestTeardownPresenterReleasedBySessionEnd);
        RUN(TestStalledTeardownDoesNotKeepLaterSwapchains);
        RUN(TestThreadedPauseRetryMsfsTiming);
        RUN(TestThreadedDestroyedSpace);
        RUN(TestThreadedKeepsOtherLayers);
        RUN(TestThreadedRepeatsAreNotDistinct);
    }
    g_jit = false;
    RUN(TestThreadedMsfsTiming);
    RUN(TestDampenedEndsAreNotCompensated);
    RUN(TestThreadedUnsupportedLayerPresentsInline);
    RUN(TestOverlappingWaitIsHeld);
    RUN(TestUnclaimedFrameIsDemoted);
    RUN(TestSameThreadDoubleWait);
    RUN(TestStopDuringRuntimeWait);
    RUN(TestDepthDescriptionLogged);
    // A long session: video memory moving between engagements, pauses far
    // apart, and what the summaries and the log say about both.
    RUN(TestCanvasRingAcrossEngagements);
    RUN(TestCanvasRingAfterAFailedRecording);
    RUN(TestRetriesRestoredAfterQuietStretch);
    RUN(TestRetriesNotRestoredByALongPause);
    RUN(TestDynamicSummaryShowsHold);
    RUN(TestViewExtentChangesLogged);
    RUN(TestDepthEyes);
    RUN(TestDepthValidator);
    RUN(TestOpenCompositeAbandonsFrames);
    RUN(TestSingleAbandonedFrameLeavesNothingBehind);
    RUN(TestAbandonedBeforeFirstEnd);
    for (const bool jit : {false, true}) {
        g_jit = jit;
        RUN(TestThreadedOpenCompositeAbandonsFrames);
        RUN(TestThreadedBeginBeforeOtherThreadsEnd);
        RUN(TestThreadedExitAtAbandonedFrame);
        RUN(TestThreadedWaitThreadEndsOneFrame);
    }
    g_jit = false;
    RUN(TestCrossThreadOverlapStillDemotes);
    RUN(TestWaitThreadSeparateFromEndThread);
    RUN(TestRefusedCaptureUsage);
    RUN(TestOutputWaitTimeout);
    RUN(TestOutputFormatFallback);
    RUN(TestFailuresRetryAndToggle);
    RUN(TestFlippedImageRectPauses);
    RUN(TestUncapturedFramesAreSkipped);
    RUN(TestSettingsAndSessionChanges);
    RUN(TestDiagnosticViewLogged);
    RUN(TestFirstFramesLogged);
    RUN(TestUnavailableWithoutBackend);
    RUN(TestOsdDescription);
    RUN(TestOsdRuntimeHalving);
    // A runtime halving the frame rate (its motion smoothing).
    RUN(TestRuntimeHalvingStandsDown);
    RUN(TestRuntimeHalvingRecovers);
    RUN(TestRuntimeHalvingPush);
    RUN(TestRuntimeHalvingNotReported);
    RUN(TestRuntimeHalvingClears);
    RUN(TestRuntimeHalvingClearedDoesNotStandDown);
    RUN(TestRuntimeHalvingRetriesBriefly);
    RUN(TestAutoStandsDownForRuntimeHalving);
    RUN(TestAutoHalvingHoldRunsOut);
    RUN(TestAutoKeepsReportedHalving);
    RUN(TestAutoProbesReportedHalving);
    // SteamVR with Pimax's headset driver.
    RUN(TestEchoRuntimeKeepsRefresh);
    RUN(TestEchoRuntimeLateWake);
    RUN(TestEchoRuntimeClearsHalving);
    RUN(TestAutoStepsUpOnEchoRuntime);
    RUN(TestEchoHitchKeepsRefresh);
    // Quad views Frame Generation composes itself.
    GROUP("quad");
    RUN(TestQuadClaimAndCompose);
    RUN(TestQuadSetupThroughComposedFrame);
    RUN(TestQuadFallbackShownAsIs);
    RUN(TestQuadNeverSubmitsFourViews);
    RUN(TestQuadClaimAheadOfDroppedFrames);
    RUN(TestQuadKeepsRealFramesInset);
    RUN(TestQuadDeclinedSwitchesToCanvas);
    RUN(TestQuadWriteFailuresDecline);
    RUN(TestQuadStandbyRecordsViewTargets);
    RUN(TestQuadClaimNeedsLatestCapture);
    RUN(TestQuadOutputsResized);
    RUN(TestJitOutputReleaseRefusal);
    RUN(TestQuadAsIsShowsNewestImage);
    RUN(TestQuadNoOpenFrameOnBlankingRuntime);
    RUN(TestQuadFailedWriteRepeatsLastShown);
    RUN(TestQuadRetiredOutputsFreed);
    RUN(TestQuadHeadsetOffBreak);
    RUN(TestQuadDynamicCycle);
    RUN(TestJitRingExhaustion);
    RUN(TestQuadStaleMotion);
    RUN(TestQuadDynamicDeepRing);
    RUN(TestQuadComposeStallOnce);
    // Runtime clocks that misbehave (Varjo's, SteamVR's): last, so the tests
    // above keep the timing they had beside the policy tests.
    GROUP("clocks");
    RUN(TestVarjoClockJumpDynamic);
    RUN(TestVarjoClockJumpWhilePresenting);
    RUN(TestVarjoTransientThrottle);
    RUN(TestSteamVrLagIsNotDisplaced);
    RUN(TestLowFirstClockSample);
    RUN(TestStalledClockWhilePresenting);
    RUN(TestClampedDisplayTimes);
    RUN(TestToolkitTurboAbove);
    RUN(TestAutoHoldsWhileClockDisplaced);
    RUN(TestAutoSettlesAfterClockRecovery);
    RUN(TestAutoLeavesLateCeiling);
    for (const bool jit : {true, false}) {
        g_jit = jit;
        RUN(TestAutoProbesNeedRoom);
    }
    RUN(TestAutoGpuBoundProbeReturnsPromptly);
    RUN(TestAutoProbeAllowsLatencyAndShortHitch);
    GROUP("probe_burst");
    RUN(TestAutoProbeSurvivesTransitionBurst);
    // Auto's rules against a user's sessions (Star Citizen and Starfield,
    // 2026-11-21): scenarios of several seconds each.
    GROUP("auto");
    RUN(TestAutoToggleStartsFresh);
    RUN(TestAutoCadenceLeavesOutUnrelatedFrames);
    RUN(TestAutoEngagesBelowRefresh);
    RUN(TestAutoLowestRate);
    RUN(TestAutoRateWaitsForSwapchains);
    RUN(TestAutoHoversByMarginAlone);
    RUN(TestAutoHoversWithoutFlapping);
    RUN(TestAutoGpuBoundNotProbedToFullRate);
    RUN(TestAutoProbesDownEarly);
    RUN(TestAutoHitchStepsBackSoon);
    // The probe tests from before the rules, with the rules on: what they
    // assert must hold either way (a game that cannot run at full rate is
    // not probed there, a failed probe returns promptly, capture latency
    // alone refuses no probe, a lighter scene steps down). They start where
    // a session's swapchains were just made, which the rules would take for
    // a mode switch; the rate rule runs on its own times (two seconds below
    // the threshold, as in a session), which these tests' single late frames
    // and bursts are measured against.
    g_auto_rules = FrameGenAutoRules{};
    g_auto_rules.swapchain_settle = 0ms;
    g_start_dynamic_policy = FrameGenDynamicPolicy{};
    RUN(TestAutoLeavesLateCeiling);
    for (const bool jit : {true, false}) {
        g_jit = jit;
        RUN(TestAutoProbesNeedRoom);
    }
    g_jit = false;
    RUN(TestAutoGpuBoundProbeReturnsPromptly);
    RUN(TestAutoProbeAllowsLatencyAndShortHitch);
    g_auto_rules = AutoRulesOff();
    g_start_dynamic_policy.reset();
    g_jit = false;
    // The lead against hitches and late frames.
    GROUP("lead");
    RUN(TestClockLogPairs);
    RUN(TestSteamVrMissedRefresh);
    RUN(TestLeadAfterRepeatedHitches);
    RUN(TestLeadIgnoresRareHitchBursts);
    RUN(TestLeadHitchesDoNotRatchet);
    RUN(TestLeadRisesForFrequentLates);
    RUN(TestHitchReturnsToProvenLead);
    RUN(TestRaisedFloorProbesBackOff);
    RUN(TestHitchDuringProbeBack);
    RUN(TestPassedOverFramesKeepLead);
    RUN(TestLeadFollowsLoweredCap);
    for (const bool jit : {true, false}) {
        g_jit = jit;
        RUN(TestLoadingFramesDoNotRaiseLead);
    }
    g_jit = false;
    // The lead's ceiling from the history ring.
    GROUP("ceiling");
    RUN(TestRingLeadFloor);
    RUN(TestLeadCeilingFollowsRing);
    RUN(TestLeadCeilingDynamicFollowsSpacing);
    RUN(TestLeadCeilingDynamicFloor);
    RUN(TestLeadCeilingDynamicSlowsDown);
    RUN(TestLeadCeilingIgnoresFallbackExhaustion);
    RUN(TestLeadCeilingIgnoresLateWrites);
    RUN(TestLeadCeilingInactiveOnShortRing);
    RUN(TestLeadCeilingSummaryAndSwitch);
    RUN(TestLeadCeilingProbeAndTrial);
    RUN(TestLeadCeilingRaisesOnBursts);
    RUN(TestLeadCeilingActsThroughHitches);
    if (g_group) {
        RunPolicyTests();
        if (g_tests_run == 0 && !std::getenv("FG_TEST_ONLY")) {
            std::cerr << "FAILED: no tests in group " << g_group << std::endl;
            return 1;
        }
    } else if (!policy) {
        RunPolicyTests();
    } else {
        DWORD code = 1;
        WaitForSingleObject(policy, INFINITE);
        GetExitCodeProcess(policy, &code);
        CloseHandle(policy);
        if (code != 0) {
            std::cerr << "FAILED: the policy tests (exit code " << code << ")" << std::endl;
            return 1;
        }
    }
    std::cout << "depthxr_framegen_presenter_tests passed\n";
    return 0;
}
