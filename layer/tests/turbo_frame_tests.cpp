#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <future>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include <Windows.h>
#include <d3d11.h>
#include <d3d12.h>
#include <wrl/client.h>
#include <openxr/openxr_platform.h>

#include "depthxr/openxr_layer.h"
#include "depthxr/framegen_gpu.h"
#include "depthxr/runtime_pacing.h"
#include "depthxr/turbo_metrics.h"
#include "depthxr/turbo_probe_guard.h"
#include "depthxr/upstream_turbo.h"

using namespace std::chrono_literals;

namespace depthxr {

// Test-only access to the singleton's frame-pacing state. The production DLL
// is compiled without DEPTHXR_TESTING, so this peer cannot affect its ABI or
// hot paths.
class TurboFrameTestPeer {
  public:
    enum class Source { kForced, kProbing, kFallback };

    struct HandoffStats {
        bool active{false};
        bool wait_valid{false};
        bool wait_completed{false};
        std::uint64_t armed{0};
        std::uint64_t wait_intercepts{0};
        std::uint64_t begin_intercepts{0};
        std::uint64_t second_poll_blocks{0};
        std::uint64_t cancellations{0};
    };

    static OpenXrLayer& Layer() {
        return OpenXrLayer::Instance();
    }

    static void Prepare(TurboPacingMode mode,
                        PFN_xrWaitFrame wait_frame,
                        PFN_xrBeginFrame begin_frame,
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
                mode == TurboPacingMode::kSequenced ? TurboPacingSetting::kSequenced
                                                    : TurboPacingSetting::kAsync;
            layer.current_exe_name_ = "turbo-frame-tests.exe";
            layer.runtime_name_ = "Fake OpenXR Runtime";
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

    static void Experiment(bool wait_for_submit = false, int prediction = 100, int limit = 0) {
        auto& layer = Layer();
        layer.turbo_experiment_.enabled = true;
        layer.turbo_experiment_.wait_for_submit = wait_for_submit;
        layer.turbo_experiment_.prediction_percent = prediction;
        layer.turbo_experiment_.frame_limit = limit;
        layer.turbo_effective_active_.store(true);
        layer.turbo_effective_async_.store(true);
    }

    static XrResult XRAPI_CALL Clock(XrInstance, const LARGE_INTEGER*, XrTime* time) {
        *time = 10'000'000'000;
        return XR_SUCCESS;
    }

    static void PredictionFixture(bool clock) {
        auto& layer = Layer();
        std::scoped_lock lock(layer.turbo_mutex_);
        std::promise<void> ready;
        ready.set_value();
        layer.turbo_async_wait_ = ready.get_future().share();
        layer.turbo_async_wait_completed_ = true;
        layer.turbo_async_wait_polled_ = false;
        layer.turbo_last_predicted_display_time_ = 10'020'000'000;
        layer.turbo_max_returned_display_time_ = 10'000'000'000;
        layer.turbo_convert_counter_time_ = clock ? reinterpret_cast<PFN_xrVoidFunction>(&Clock) : nullptr;
        // No app frame is waiting to end: this wait's frame ends in the pending wait's.
        layer.turbo_prediction_history_.Reset();
    }

    static void EndAppFrame(XrTime display_time) {
        auto& layer = Layer();
        std::scoped_lock lock(layer.turbo_mutex_);
        layer.turbo_prediction_history_.AppEnd(display_time);
    }

    static bool IsForced() { return Layer().turbo_pacing_source_ == OpenXrLayer::TurboPacingSource::kForced; }
    static void DisableEffectiveTurbo() { Layer().turbo_effective_active_.store(false); }
    static void Toggle(bool enabled) { Layer().turbo_toggle_enabled_ = enabled; }
    static void Suspend() { Layer().turbo_auto_suspended_.store(true, std::memory_order_relaxed); }
    static void ConfigureTurbo(bool enabled) {
        auto& layer = Layer();
        std::scoped_lock lock(layer.mutex_);
        layer.resolved_settings_.turbo.enabled = enabled;
    }
    static bool PacingResolved() { return Layer().turbo_pacing_resolved_; }
    static void MetricsFrame(bool capturing) {
        Layer().RecordTurboMetricsFrame(false, 0.0, false,
            capturing ? TurboMetricsMode::kAlways : TurboMetricsMode::kOff, capturing);
    }
    static void ResetMetrics() { Layer().ResetTurboMetricsState(); }
    // An application LOCAL space that Pivot also anchors to.
    static void TrackSpaceAsAnchor(XrSpace space) {
        auto& layer = Layer();
        std::scoped_lock lock(layer.mutex_);
        layer.tracked_local_spaces_.insert(space);
        layer.pivotxr_translation_anchor_ = OpenXrLayer::PivotTranslationAnchor{XrVector3f{}, space};
    }
    static bool SpaceTrackedAsLocal(XrSpace space) {
        auto& layer = Layer();
        std::scoped_lock lock(layer.mutex_);
        return layer.tracked_local_spaces_.contains(space);
    }
    static bool SpaceKnown(XrSpace space) {
        auto& layer = Layer();
        std::scoped_lock lock(layer.mutex_);
        return layer.tracked_local_spaces_.contains(space) ||
               (layer.pivotxr_translation_anchor_ && layer.pivotxr_translation_anchor_->space == space);
    }
    static void ForgetAnchor() {
        auto& layer = Layer();
        std::scoped_lock lock(layer.mutex_);
        layer.pivotxr_translation_anchor_.reset();
    }
    static XrResult DestroySpace(XrSpace space, PFN_xrDestroySpace runtime) {
        auto& layer = Layer();
        const auto previous = layer.next_destroy_space_;
        layer.next_destroy_space_ = runtime;
        const XrResult result = layer.DestroySpace(space);
        layer.next_destroy_space_ = previous;
        return result;
    }
    // xrBeginSession's Turbo settings line, in a session Turbo yielded to FG.
    static void SessionSettingsAfterYield() {
        auto& layer = Layer();
        std::scoped_lock lock(layer.mutex_);
        layer.turbo_yielded_to_framegen_ = true;
        layer.ConfigureTurboExperiment();
        layer.turbo_yielded_to_framegen_ = false;
    }
    // Two frames five seconds apart: the second ends a pacing window.
    static void PacingWindow(bool framegen_owns_pacing, bool turbo_engaged) {
        auto& layer = Layer();
        layer.framegen_owns_pacing_.store(framegen_owns_pacing);
        layer.pacing_window_start_.reset();
        layer.pacing_last_end_time_.reset();
        const auto start = std::chrono::steady_clock::now();
        layer.RecordFramePacing(start, start, start + 1ms, turbo_engaged);
        layer.RecordFramePacing(start + 6s, start + 6s, start + 6s + 70ms, turbo_engaged);
        layer.framegen_owns_pacing_.store(false);
    }
    // Binding-gated metrics capture, started by a press.
    static void ArmMetricsBinding() {
        auto& layer = Layer();
        layer.turbo_metrics_capture_armed_ = true;
        layer.turbo_metrics_binding_was_down_ = true;
    }
    static bool MetricsBindingArmed() { return Layer().turbo_metrics_capture_armed_; }
    // The frame thread's poll of the capture binding.
    static bool PollMetricsBinding() { return Layer().IsTurboMetricsCaptureArmed({}, 100); }
    static void WaitMetrics() {
        if (Layer().turbo_metrics_write_future_.valid()) Layer().turbo_metrics_write_future_.wait();
    }
    static void BlockMetricsWriter(std::shared_future<void> gate) {
        auto& layer = Layer();
        auto previous = std::move(layer.turbo_metrics_write_future_);
        layer.turbo_metrics_write_future_ = std::async(std::launch::async,
            [previous = std::move(previous), gate]() mutable {
                if (previous.valid()) previous.wait();
                gate.wait();
            });
    }
    static void FlushMetrics() { Layer().FlushTurboMetrics(false); }
    static bool OsdStateTransitions() {
        auto& layer=Layer();
        layer.resolved_settings_={}; layer.resolved_settings_.core.enabled=true;
        layer.resolved_settings_.turbo.enabled=false;
        layer.turbo_toggle_enabled_=true; layer.turbo_recovery_blocked_=false;
        layer.turbo_auto_suspended_=false; layer.turbo_effective_active_=false;
        bool ok=layer.BuildOsdSnapshot().turbo=="Disabled";
        layer.resolved_settings_.turbo.enabled=true; layer.turbo_toggle_enabled_=false;
        auto snapshot=layer.BuildOsdSnapshot();
        ok=ok && snapshot.turbo=="Enabled / Off" && snapshot.modules.find("Turbo")!=std::string::npos;
        layer.turbo_toggle_enabled_=true; layer.turbo_effective_active_=true; layer.turbo_effective_async_=true;
        ok=ok && layer.BuildOsdSnapshot().turbo=="Async";
        layer.turbo_metrics_active_.store(true);
        ok=ok && layer.BuildOsdSnapshot().turbo=="Async / Analyzing";
        layer.turbo_toggle_enabled_=false;
        ok=ok && layer.BuildOsdSnapshot().turbo=="Enabled / Off / Analyzing";
        layer.turbo_metrics_active_.store(false); layer.turbo_toggle_enabled_=true;

        layer.resolved_settings_.pivotxr.enabled=true;
        PivotXrResolvedProfile profile; profile.name="DCS Stepped";
        layer.resolved_settings_.pivotxr.profiles={profile}; layer.pivotxr_active_profile_index_=0;
        layer.pivotxr_engaged_=true; layer.pivotxr_activation_gain_=1; layer.pivotxr_quick_view_active_=false; layer.pivotxr_quick_view_transitioning_=false;
        layer.pivotxr_manual_view_transition_={}; layer.pivotxr_profile_view_transition_={};
        layer.pivotxr_profile_view_transition_.current.yaw_radians=.1;
        // Without Snap Views the nudge joins the single Pivot line.
        ok=ok && layer.BuildOsdSnapshot().pivot=="Motion: Active / Continuous + Nudge / DCS Stepped" &&
            layer.BuildOsdSnapshot().pivot_secondary.empty();
        layer.pivotxr_engaged_=false; layer.pivotxr_activation_gain_=0; layer.pivotxr_profile_view_transition_={};
        ok=ok && layer.BuildOsdSnapshot().pivot=="Motion: Off";
        layer.pivotxr_engaged_=true; layer.resolved_settings_.pivotxr.enabled=false;
        ok=ok && layer.BuildOsdSnapshot().pivot=="Motion: Disabled";
        layer.pivotxr_engaged_=false;
        return ok;
    }
    static bool LimiterReset() { return !Layer().turbo_limit_deadline_.has_value(); }

    static void Cleanup() {
        OpenXrLayer& layer = Layer();
        layer.StopTurboAsyncWorker();
        layer.ResetTurboFrameState();
    }

    // Starts Frame Generation through the layer's own session hook, with a
    // fake GPU backend and fake swapchain entry points.
    static void PrepareFrameGen(XrSession session, FrameGenPresenter::GpuFactory factory,
                                const FrameGenSwapchainDispatch& xr) {
        OpenXrLayer& layer = Layer();
        std::scoped_lock lock(layer.mutex_);
        layer.resolved_settings_.framegen.enabled = true;
        // Auto starts at full rate; these tests need an engaged 2x session.
        layer.resolved_settings_.framegen.multiplier = FrameGenMultiplier::k2;
        layer.next_enumerate_swapchain_formats_ = xr.formats;
        layer.next_create_swapchain_ = xr.create;
        layer.next_destroy_swapchain_ = xr.destroy;
        layer.next_enumerate_swapchain_images_ = xr.images;
        layer.next_acquire_swapchain_image_ = xr.acquire;
        layer.next_wait_swapchain_image_ = xr.wait;
        layer.next_release_swapchain_image_ = xr.release;
        layer.framegen_gpu_factory_ = std::move(factory);
        layer.StartFrameGen(session, nullptr);
        layer.framegen_.SetEngagementPolicy(2, std::chrono::milliseconds(0));
    }

    static void StopFrameGen() {
        OpenXrLayer& layer = Layer();
        std::scoped_lock lock(layer.mutex_);
        layer.framegen_.Stop();
        layer.framegen_owns_pacing_.store(false);
        layer.framegen_session_enabled_ = false;
        layer.turbo_yielded_to_framegen_ = false;
        layer.framegen_gpu_factory_ = CreateFrameGenGpu;
        layer.resolved_settings_.framegen = {};
    }

    // A session Frame Generation latches starts with no frame of Turbo's open:
    // the harness otherwise models a Turbo pipeline mid-flight.
    static void FreshSession() {
        auto& layer = Layer();
        std::scoped_lock lock(layer.turbo_mutex_);
        ++layer.turbo_session_instance_id_;
        layer.turbo_abandoned_synthetic_unbegun_ = 0;
        layer.turbo_abandoned_synthetic_unended_ = 0;
        layer.turbo_has_adopted_abandoned_wait_ = false;
        layer.turbo_frame_begun_ = false;
        layer.turbo_begin_owed_ = false;
    }
    // An instance's first load of the settings file at `config`, into a new log
    // at `log`, begun as xrCreateInstance begins one. Returns that log's path.
    static std::filesystem::path LoadConfigFile(const std::filesystem::path& config, const std::filesystem::path& log) {
        auto& layer = Layer();
        std::scoped_lock lock(layer.mutex_);
        layer.BeginInstanceLogLocked(log);
        layer.config_path_ = config;
        layer.has_loaded_config_ = false;
        layer.ReloadConfigIfNeeded();
        return layer.logger_.ActiveLogPath();
    }
    // The settings file is read again now (as the layer's watcher does).
    static void PollConfigFile() { Layer().PollConfigFile(); }
    static void StartWatcher() { Layer().StartConfigWatcher(); }
    static void StopWatcher() { Layer().StopConfigWatcher(); }
    // Logs to `log` from now on, as a new instance does.
    static void StartLog(const std::filesystem::path& log) {
        auto& layer = Layer();
        std::scoped_lock lock(layer.mutex_);
        layer.BeginInstanceLogLocked(log);
    }
    // Closes the log file, so the folder holding it can be removed: the next
    // line would open `log`, which is in that folder too.
    static void ReleaseLog(const std::filesystem::path& log) { Layer().logger_.Initialize(log); }
    // The frame that follows a logged wait for a steady cadence.
    static void CadenceJustStabilized() { Layer().turbo_cadence_pause_logged_ = true; }
    static ConfigDocument LoadedConfig() {
        auto& layer = Layer();
        std::scoped_lock lock(layer.mutex_);
        return layer.config_;
    }
    // The log so far: an error reaches the file at once, with everything
    // logged before it.
    static std::string Log() {
        static int reads = 0;
        auto& layer = Layer();
        layer.logger_.Error("Turbo frame tests: log read " + std::to_string(++reads) + ".");
        std::ifstream stream(layer.logger_.ActiveLogPath(), std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(stream), {});
    }
    // Forgets the test's settings file and lets its log go.
    static void UnloadConfigFile(const std::filesystem::path& log) {
        auto& layer = Layer();
        std::scoped_lock lock(layer.mutex_);
        layer.config_path_.clear();
        layer.has_loaded_config_ = false;
        layer.BeginInstanceLogLocked(log);
    }
    // A settings.json reload: a new document, re-resolved as the frame loop does.
    static void ReloadConfig(const ConfigDocument& config) {
        auto& layer = Layer();
        std::scoped_lock lock(layer.mutex_);
        layer.config_ = config;
        ++layer.config_generation_;
        layer.RefreshResolvedSettings();
    }
    // A session ended and the next created with the same handle, as Virtual
    // Desktop hands one back under OpenComposite, the settings being `config`
    // (no file is read): whether the OSD is drawn in the first session and in
    // the second.
    static std::pair<bool, bool> OsdDrawnAcrossReusedHandle(const ConfigDocument& config, XrSession session) {
        auto& layer = Layer();
        std::scoped_lock lock(layer.mutex_);
        const ConfigDocument previous = layer.config_;
        const bool loaded = layer.has_loaded_config_;
        layer.config_ = config;
        layer.has_loaded_config_ = true;
        ++layer.config_generation_;
        const auto create = [&] { // xrCreateSession: reset, take the handle, resolve
            layer.ResetSessionState();
            layer.active_session_ = session;
            layer.RefreshResolvedSettings();
            return layer.osd_monitoring_.load();
        };
        const bool first = create();
        layer.ResetSessionState(); // xrDestroySession
        const bool second = create();
        layer.ResetSessionState();
        layer.config_ = previous;
        layer.has_loaded_config_ = loaded;
        ++layer.config_generation_;
        return {first, second};
    }
    // What runs under the settings last resolved: whether the OSD is drawn,
    // whether the Frame Generation toggle is polled (a poll now), and the
    // features the resolved settings leave on.
    struct ResolvedFeatures {
        bool osd{false};
        bool framegen_toggle_polled{false};
        bool core{false}, depth{false}, pivot{false}, turbo{false}, framegen{false}, head_prediction{false};
    };
    static ResolvedFeatures Features() {
        auto& layer = Layer();
        std::scoped_lock lock(layer.mutex_);
        layer.framegen_binding_last_poll_time_.reset();
        layer.PollFrameGenToggle();
        const ResolvedRuntimeConfig& resolved = layer.resolved_settings_;
        return {layer.osd_monitoring_.load(), layer.framegen_binding_last_poll_time_.has_value(),
                resolved.core.enabled, resolved.depthxr.enabled, resolved.pivotxr.enabled,
                resolved.turbo.enabled, resolved.framegen.enabled, resolved.framegen.extend_head_prediction};
    }
    // `session` as a running Quadviews session (four views latched until it
    // ends), or no session's Quadviews at all (XR_NULL_HANDLE).
    static void QuadViewsSession(XrSession session) {
        auto& layer = Layer();
        std::scoped_lock lock(layer.mutex_);
        layer.active_session_ = session;
        layer.quadviews_session_active_ = session != XR_NULL_HANDLE;
        layer.deferred_quadviews_config_active_.reset();
    }
    static bool TurboEffective() { return Layer().turbo_effective_active_.load(); }
    static void SetToolkitAbove(bool above) { Layer().openxr_toolkit_above_ = above; }
    static bool UpstreamTurboSeen() {
        std::scoped_lock lock(Layer().turbo_mutex_);
        return Layer().upstream_turbo_.Seen();
    }
    static bool TurboYielded() {
        auto& layer = Layer();
        std::scoped_lock lock(layer.mutex_);
        return layer.turbo_yielded_to_framegen_;
    }
    static FrameGenPresenter& FrameGen() { return Layer().framegen_; }
    static bool FrameGenOwnsPacing() { return Layer().framegen_owns_pacing_.load(); }
    static bool TurboInterceptionRequired() { return Layer().turbo_frame_interception_required_.load(); }
    static bool TurboConfigured() { return Layer().resolved_settings_.turbo.enabled; }
    static OsdSnapshot Snapshot() {
        OpenXrLayer& layer = Layer();
        std::scoped_lock lock(layer.mutex_);
        return layer.BuildOsdSnapshot();
    }
    // The OSD's modules line for a Quadviews session, before it begins
    // (nullopt) or once it has begun with `begun`.
    static std::string QuadViewsSessionModules(std::optional<XrViewConfigurationType> begun) {
        OpenXrLayer& layer = Layer();
        std::scoped_lock lock(layer.mutex_);
        layer.quadviews_session_active_ = true;
        layer.has_active_primary_view_configuration_ = begun.has_value();
        layer.active_primary_view_configuration_type_ = begun.value_or(XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO);
        std::string modules = layer.BuildOsdSnapshot().modules;
        layer.quadviews_session_active_ = false;
        layer.has_active_primary_view_configuration_ = false;
        layer.active_primary_view_configuration_type_ = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
        return modules;
    }

    static XrResult ForwardEndFrame(XrSession session, const XrFrameEndInfo* frame_end_info) {
        OpenXrLayer& layer = Layer();
        std::unique_lock lock(layer.mutex_);
        return layer.ForwardEndFrame(session, frame_end_info, lock);
    }

    static HandoffStats Handoff() {
        OpenXrLayer& layer = Layer();
        std::scoped_lock lock(layer.turbo_mutex_);
        return {
            layer.turbo_async_handoff_active_,
            layer.turbo_async_wait_.valid(),
            layer.turbo_async_wait_completed_,
            layer.turbo_async_handoff_armed_total_,
            layer.turbo_async_handoff_wait_intercepts_,
            layer.turbo_async_handoff_begin_intercepts_,
            layer.turbo_async_handoff_second_poll_blocks_,
            layer.turbo_async_handoff_cancellations_,
        };
    }

    static int SequencedState() {
        OpenXrLayer& layer = Layer();
        std::scoped_lock lock(layer.turbo_mutex_);
        return static_cast<int>(layer.turbo_seq_state_);
    }

    static int EngagingState() {
        return static_cast<int>(OpenXrLayer::TurboSequencedState::kEngaging);
    }

    static void StalePrediction() {
        auto& layer = Layer();
        std::scoped_lock lock(layer.turbo_mutex_);
        layer.turbo_last_predicted_display_time_ = 10'000'000'000;
        layer.turbo_max_returned_display_time_ = 20'000'000'000;
    }

    static int ActiveState() {
        return static_cast<int>(OpenXrLayer::TurboSequencedState::kActive);
    }

    static std::optional<TurboPredictionHistory::Prediction> Prediction(XrTime time) {
        auto& layer = Layer();
        std::scoped_lock lock(layer.turbo_mutex_);
        return layer.turbo_prediction_history_.Find(time);
    }

    static bool WaitForAsyncPrediction() {
        auto& layer = Layer();
        std::shared_future<void> pending;
        {
            std::scoped_lock lock(layer.turbo_mutex_);
            pending = layer.turbo_async_wait_;
        }
        return pending.valid() && pending.wait_for(2s) == std::future_status::ready;
    }

    static void SetPolicy(TurboPacingMode mode, Source source) {
        OpenXrLayer& layer = Layer();
        layer.turbo_pacing_mode_ = mode;
        switch (source) {
        case Source::kForced:
            layer.turbo_pacing_source_ = OpenXrLayer::TurboPacingSource::kForced;
            break;
        case Source::kProbing:
            layer.turbo_pacing_source_ = OpenXrLayer::TurboPacingSource::kProbing;
            break;
        case Source::kFallback:
            layer.turbo_pacing_source_ = OpenXrLayer::TurboPacingSource::kFallback;
            break;
        }
        layer.turbo_drain_timeout_count_ = 0;
        layer.turbo_timeout_window_start_.reset();
        layer.turbo_pacing_verdict_pending_ = false;
        layer.turbo_auto_suspended_.store(false, std::memory_order_relaxed);
        // These policy tests count every stall: no engagement grace. The
        // probe-grace tests restore the shipping limits.
        TurboProbeGuard::Limits immediate;
        immediate.grace = immediate.hitch_grace = immediate.max_grace = 0ms;
        layer.turbo_probe_guard_.Configure(immediate);
    }

    static void ProbeGuardDefaults() { Layer().turbo_probe_guard_.Configure({}); }
    static void EngageProbe(std::chrono::steady_clock::time_point at) { Layer().turbo_probe_guard_.Engaged(at); }
    static void ProbeAppFrame(std::chrono::steady_clock::time_point at, double app_frame_ms) {
        Layer().turbo_probe_guard_.AppFrame(at, app_frame_ms);
    }
    static bool FallbackEarly() { return Layer().turbo_fallback_early_; }
    static bool Reprobing() { return Layer().turbo_reprobe_of_.has_value(); }
    static bool SourceIsProbing() {
        return Layer().turbo_pacing_source_ == OpenXrLayer::TurboPacingSource::kProbing;
    }
    static bool SourceIsDiscovered() {
        return Layer().turbo_pacing_source_ == OpenXrLayer::TurboPacingSource::kDiscovered;
    }
    static bool VerdictPending() { return Layer().turbo_pacing_verdict_pending_; }

    // Auto resolution against the sidecar at VECTORXR_RUNTIME_PACING_PATH,
    // keeping the runtime identity so verdicts are written for it.
    static void ResolveAutoFor(const std::string& runtime, const std::string& system) {
        auto& layer = Layer();
        layer.turbo_experiment_.enabled = false;
        layer.runtime_name_ = runtime;
        layer.runtime_version_ = "test";
        layer.system_name_ = system;
        layer.system_vendor_id_ = 7;
        layer.graphics_api_ = "D3D11";
        layer.turbo_test_started_at_ = static_cast<std::uint64_t>(RuntimeRelayUnixMilliseconds());
        layer.resolved_settings_.turbo.pacing_mode = TurboPacingSetting::kAuto;
        layer.resolved_settings_.turbo.runtime_pins.clear();
        layer.turbo_auto_suspended_.store(false, std::memory_order_relaxed);
        layer.ResolveTurboPacingModeLocked();
    }

    // A minute of healthy frames in the current mode (the verdict window).
    static void StableMinute() { Layer().NoteTurboPacingStableFrame(60000.0); }
    static void FlushPacingWrites() { Layer().DrainRuntimePacingWrites(); }
    static void ForgetRuntime() { Layer().runtime_name_.clear(); }

    static TurboPacingMode PacingMode() {
        return Layer().turbo_pacing_mode_;
    }

    static bool HandleTimeout(std::chrono::steady_clock::time_point now) {
        return Layer().HandleTurboDrainTimeout(now);
    }

    static bool AutoSuspended() {
        return Layer().turbo_auto_suspended_.load(std::memory_order_relaxed);
    }

    static std::string FailureReason() {
        Layer().DrainTurboIo();
        return Layer().TurboRecoveryReasonCached();
    }
    static double StabilityMs() { return Layer().turbo_stable_accumulated_ms_; }
    static void ConfigureRecovery(const std::filesystem::path& path) {
        auto& layer = Layer();
        layer.DrainTurboIo();
        TurboRecoveryRecord identity;
        identity.fingerprint = "turbo-frame-failure-simulation";
        identity.application = layer.current_exe_name_;
        identity.runtime = layer.runtime_name_;
        identity.process_id = GetCurrentProcessId();
        identity.process_created = TurboProcessCreationTime();
        layer.ConfigureTurboRecoveryLocked(path, std::move(identity));
        layer.resolved_settings_.turbo.interrupted_session_recovery = true;
    }
    static void ClearRecoveryConfig() {
        auto& layer = Layer();
        layer.ConfigureTurboRecoveryLocked({}, {});
        layer.turbo_recovery_blocked_.store(false);
    }
    static void EnqueueIo(std::function<void()> task) { Layer().EnqueueTurboIo(std::move(task)); }
    static bool DrainIo(std::chrono::milliseconds timeout) { return Layer().DrainTurboIo(timeout); }
    static bool CompleteRecoveryBounded(std::chrono::milliseconds timeout) {
        return Layer().CompleteTurboRecoveryBounded(timeout);
    }
    static void StopIoWorkerBounded(std::chrono::milliseconds timeout) { Layer().StopTurboIoWorker(timeout); }
    static bool TryAutoFallback(const std::string& reason, bool retired_async_wait = false) {
        auto& layer = Layer();
        std::scoped_lock lock(layer.mutex_);
        return layer.TryTurboAutoFallbackLocked(reason, std::chrono::steady_clock::now(), retired_async_wait);
    }
    static bool RecoveryBlocked() { return Layer().turbo_recovery_blocked_.load(); }
    static bool PrepareRecovery(bool enabled, bool retry, const std::string& mode) {
        return Layer().PrepareTurboRecoveryOffThread(enabled, retry, mode, nullptr);
    }
    static XrResult XRAPI_CALL EndSessionStub(XrSession) { return XR_SUCCESS; }
    static XrResult EndFaultedSession() {
        auto& layer = Layer();
        const auto previous = layer.next_end_session_;
        layer.next_end_session_ = &EndSessionStub;
        const auto result = layer.EndSession(XR_NULL_HANDLE);
        layer.next_end_session_ = previous;
        return result;
    }
    static bool ProbeRequired() {
        auto& layer = Layer();
        std::scoped_lock lock(layer.turbo_mutex_);
        return layer.turbo_begin_probe_required_;
    }
    static XrTime ClampLocateTime(XrTime time) { return Layer().ClampTurboLocateTime(time); }
    static void ArmAsyncHandoffForTest(XrTime runtime_prediction) {
        auto& layer = Layer();
        std::scoped_lock lock(layer.turbo_mutex_);
        layer.turbo_async_handoff_active_ = true;
        layer.turbo_last_predicted_display_time_ = runtime_prediction;
        layer.runtime_latest_wait_prediction_.store(runtime_prediction, std::memory_order_release);
    }
    static bool WaitsBeforeBegin() { return Layer().turbo_async_waits_before_begin_; }
    static bool DrainBounded(std::chrono::milliseconds timeout) { return Layer().DrainTurboAsyncWait(timeout); }
    static void ResetFrameState() { Layer().ResetTurboFrameState(); }
    static void StopWorker() { Layer().StopTurboAsyncWorker(); }
    static bool WorkerJoinable() { return Layer().turbo_async_worker_.joinable(); }
    // A worker let go inside the runtime's xrWaitFrame is still there.
    static bool AbandonedWaitPending() { return Layer().TurboAbandonedWaitPending(); }
    // Turbo engaged, as the frame thread last left it.
    static void EngageEffectiveTurbo() { Layer().turbo_effective_active_.store(true); }
    static std::shared_future<void> WorkerCompletion() {
        auto& layer = Layer();
        std::scoped_lock lock(layer.turbo_mutex_);
        return layer.turbo_async_worker_job_;
    }
    static bool StaleCompletionPublished() {
        auto& layer = Layer();
        std::scoped_lock lock(layer.turbo_mutex_);
        return layer.turbo_async_wait_completed_ || layer.turbo_async_wait_.valid() ||
               layer.runtime_latest_wait_prediction_.load() != 0;
    }
    static std::filesystem::path SnapshotPath(const std::filesystem::path& log) {
        return TurboTimingTrace::SnapshotPath(log, 0);
    }
    static std::filesystem::path StartRecorder(const std::filesystem::path& path) {
        auto& layer = Layer();
        layer.logger_.Initialize(path);
        layer.logger_.SetLevel(LogLevel::Debug);
        layer.turbo_trace_.Start(layer.logger_);
        return layer.logger_.ActiveLogPath();
    }
    static bool RecorderRunning() { return Layer().turbo_trace_.Enabled(); }
    static XrResult DestroySession(XrSession session, PFN_xrDestroySession runtime) {
        auto& layer = Layer();
        const auto previous = layer.next_destroy_session_;
        layer.next_destroy_session_ = runtime;
        const XrResult result = layer.DestroySession(session);
        layer.next_destroy_session_ = previous;
        return result;
    }
    static XrResult EndSession(XrSession session, PFN_xrEndSession runtime) {
        auto& layer = Layer();
        const auto previous = layer.next_end_session_;
        layer.next_end_session_ = runtime;
        const XrResult result = layer.EndSession(session);
        layer.next_end_session_ = previous;
        return result;
    }
    static XrResult BeginSession(XrSession session, PFN_xrBeginSession runtime) {
        auto& layer = Layer();
        bool loaded = false;
        PFN_xrBeginSession previous = nullptr;
        {
            std::scoped_lock lock(layer.mutex_);
            loaded = layer.has_loaded_config_;
            previous = layer.next_begin_session_;
            layer.has_loaded_config_ = true;
            layer.resolved_settings_generation_ = layer.config_generation_;
            layer.resolved_settings_session_ = layer.active_session_;
            layer.next_begin_session_ = runtime;
        }
        XrSessionBeginInfo info{XR_TYPE_SESSION_BEGIN_INFO};
        info.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
        const XrResult result = layer.BeginSession(session, &info);
        {
            std::scoped_lock lock(layer.mutex_);
            layer.has_loaded_config_ = loaded;
            layer.next_begin_session_ = previous;
            layer.ConfigureTurboRecoveryLocked({}, {});
        }
        return result;
    }
    // While held, Frame Generation's presenter looks like a thread a runtime
    // keeps inside a call: stopping it gives up after `wait`.
    static void HoldPresenterInRuntime(bool held, std::chrono::milliseconds wait) {
        FrameGenPresenter& framegen = Layer().framegen_;
        {
            std::scoped_lock lock(framegen.mutex_);
            framegen.compositor_running_ = held;
            framegen.compositor_stop_ = false;
        }
        framegen.SetTeardownWait(wait);
    }
    static void EndRecorder() {
        Layer().turbo_trace_.Stop();
        Layer().logger_.SetLevel(LogLevel::Info);
    }
    // Keeps the ordinary log's sampled burst open for another second.
    static void SampleNextSecond() { Layer().turbo_trace_.Burst(); }
    static void NeedSequencedCompensation() {
        auto& layer = Layer();
        std::scoped_lock lock(layer.turbo_mutex_);
        layer.turbo_seq_state_ = OpenXrLayer::TurboSequencedState::kActive;
        layer.turbo_frame_begun_ = false;
        layer.turbo_begin_owed_ = false;
    }

    static void BeforeFirstEngagement() {
        auto& layer = Layer();
        layer.turbo_cadence_ready_ = false;
        layer.turbo_cadence_healthy_streak_ = 0;
        layer.session_begin_wall_time_ = std::chrono::steady_clock::now();
    }

    static void BeginStabilityCheck() {
        auto& layer = Layer();
        layer.turbo_pacing_verdict_pending_ = true;
        layer.turbo_stable_accumulated_ms_ = 59000.0;
        layer.runtime_name_.clear(); // Never write a real pacing sidecar from this test.
    }

    static bool StillProbingAfterAnotherSecond() {
        auto& layer = Layer();
        layer.NoteTurboPacingStableFrame(1000.0);
        return layer.turbo_pacing_verdict_pending_;
    }

    static void ResolveAuto(const std::string& runtime, const std::string& system) {
        auto& layer = Layer();
        layer.runtime_name_ = runtime;
        layer.system_name_ = system;
        layer.resolved_settings_.turbo.pacing_mode = TurboPacingSetting::kAuto;
        layer.resolved_settings_.turbo.runtime_pins.clear();
        layer.ResolveTurboPacingModeLocked();
        layer.runtime_name_.clear();
    }

    // A native Varjo quad views session (Varjo compatible quadviews) with
    // Pivot, DepthXR and focus sharpening off, located and ended through the
    // layer's own hooks. The settings stay as set here: no file is read.
    static void PrepareVarjoNative(PFN_xrLocateViews locate_views, PFN_xrEndFrame end_frame) {
        auto& layer = Layer();
        std::scoped_lock lock(layer.mutex_);
        layer.has_loaded_config_ = true;
        layer.resolved_settings_ = {};
        layer.resolved_settings_.core.enabled = true;
        layer.resolved_settings_.depthxr.enabled = false;
        layer.resolved_settings_.quadviews.enabled = true;
        layer.resolved_settings_.quadviews.foveate_sharpness = 0.0;
        layer.resolved_settings_generation_ = layer.config_generation_;
        layer.resolved_settings_session_ = layer.active_session_;
        layer.quadviews_session_active_ = true;
        layer.varjo_compatible_quadviews_active_ = true;
        layer.varjo_foveated_rendering_extension_requested_ = false;
        layer.varjo_native_foveation_diagnostic_ = {};
        layer.next_locate_views_ = locate_views;
        layer.next_end_frame_ = end_frame;
        layer.turbo_frame_interception_required_.store(false, std::memory_order_release);
    }
    // Varjo focus sharpening asked for: frames take the projection rewrite
    // (the sharpen itself is skipped, with no Direct3D 11 device here).
    static void SharpenVarjoFocus() {
        auto& layer = Layer();
        std::scoped_lock lock(layer.mutex_);
        layer.resolved_settings_.quadviews.foveate_sharpness = 50.0;
    }
    // The composition-layer topology log (ObserveCompositionLayerTopology)
    // for a frame whose quad views Frame Generation claimed, or not; its
    // remaining budget after.
    static int ObserveTopology(const XrFrameEndInfo* frame, bool claimed) {
        auto& layer = Layer();
        std::scoped_lock lock(layer.mutex_);
        if (claimed) {
            layer.pending_framegen_quad_.emplace().route = FrameGenQuadRoute::kClaimed;
        }
        layer.ObserveCompositionLayerTopology(frame);
        layer.pending_framegen_quad_.reset();
        return layer.composition_topology_log_budget_;
    }
    static void ResetTopology() {
        auto& layer = Layer();
        std::scoped_lock lock(layer.mutex_);
        layer.composition_topology_log_budget_ = 12;
        layer.last_composition_topology_signature_.reset();
        layer.last_claimed_composition_topology_signature_.reset();
    }
    // Fake handles tracked as the application's VIEW and LOCAL reference
    // spaces (as xrCreateReferenceSpace tracks them), until ForgetSpaces.
    static void TrackSpaces(XrSpace view, XrSpace local) {
        auto& layer = Layer();
        std::scoped_lock lock(layer.mutex_);
        layer.tracked_view_spaces_.insert(view);
        layer.tracked_local_spaces_.insert(local);
    }
    static void ForgetSpaces(XrSpace view, XrSpace local) {
        auto& layer = Layer();
        std::scoped_lock lock(layer.mutex_);
        layer.tracked_view_spaces_.erase(view);
        layer.tracked_local_spaces_.erase(local);
    }
    // The application's xrLocateSpace through the layer's hook, the
    // runtime's being `runtime` (no settings file is read, and the settings
    // are not resolved again).
    static XrResult LocateSpace(XrSpace space, XrSpace base_space, XrTime time, PFN_xrLocateSpace runtime) {
        auto& layer = Layer();
        bool loaded = false;
        PFN_xrLocateSpace previous = nullptr;
        {
            std::scoped_lock lock(layer.mutex_);
            loaded = layer.has_loaded_config_;
            previous = layer.next_locate_space_;
            layer.has_loaded_config_ = true;
            layer.resolved_settings_generation_ = layer.config_generation_;
            layer.resolved_settings_session_ = layer.active_session_;
            layer.next_locate_space_ = runtime;
        }
        XrSpaceLocation location{XR_TYPE_SPACE_LOCATION};
        const XrResult result = layer.LocateSpace(space, base_space, time, &location);
        std::scoped_lock lock(layer.mutex_);
        layer.has_loaded_config_ = loaded;
        layer.next_locate_space_ = previous;
        return result;
    }
    // The application's xrLocateViews as the layer forwards it to the
    // runtime (LocateRuntimeViews, before Pivot and Depth), the runtime's
    // being `runtime`; as LocateSpace above for the settings.
    static XrResult LocateRuntimeViews(const XrViewLocateInfo& info, std::uint32_t capacity, std::uint32_t* count,
                                       XrView* views, PFN_xrLocateViews runtime) {
        auto& layer = Layer();
        bool loaded = false;
        PFN_xrLocateViews previous = nullptr;
        {
            std::scoped_lock lock(layer.mutex_);
            loaded = layer.has_loaded_config_;
            previous = layer.next_locate_views_;
            layer.has_loaded_config_ = true;
            layer.resolved_settings_generation_ = layer.config_generation_;
            layer.resolved_settings_session_ = layer.active_session_;
            layer.next_locate_views_ = runtime;
        }
        XrViewState state{XR_TYPE_VIEW_STATE};
        const XrResult result =
            layer.LocateRuntimeViews(XR_NULL_HANDLE, &info, &state, capacity, count, views, nullptr, nullptr,
                                     nullptr);
        std::scoped_lock lock(layer.mutex_);
        layer.has_loaded_config_ = loaded;
        layer.next_locate_views_ = previous;
        return result;
    }
    // Depth on with convergence: LocateViews shifts each eye's projection.
    // DCS World on PimaxXR, Depth Anchor on or off; an internal VIEW space
    // for Pivot's eye offsets.
    // Whether the session's runtime is taken to show the focus views with the
    // FOVs it located, as PimaxXR does for DCS World, on runtime `runtime`.
    static bool TakesFocusFovsFromLocate(const char* runtime) {
        auto& layer = Layer();
        std::scoped_lock lock(layer.mutex_);
        const std::string kept = layer.runtime_name_;
        layer.runtime_name_ = runtime;
        const bool takes = layer.RuntimeTakesFocusFovsFromLocateLocked();
        layer.runtime_name_ = kept;
        return takes;
    }
    static void PimaxDcs(bool depth_anchor) {
        auto& layer = Layer();
        std::scoped_lock lock(layer.mutex_);
        layer.application_name_ = "DCS World";
        layer.runtime_name_ = "PimaxXR (Unofficial)";
        layer.resolved_settings_.depthxr.depth_anchor = depth_anchor;
        layer.depth_anchor_toggle_inverted_ = false;
        layer.active_primary_view_configuration_type_ = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO_WITH_FOVEATED_INSET;
        layer.has_active_primary_view_configuration_ = true;
        layer.internal_view_space_ = reinterpret_cast<XrSpace>(std::uintptr_t{0x7701});
        layer.cached_eye_offset_poses_.clear();
        layer.cached_eye_offsets_display_time_ = 0;
    }
    // Pivot's eye offsets for a display time when the views it recomposes
    // could not give them: VectorXR's own quad locate.
    static bool EyeOffsets(XrTime time) {
        auto& layer = Layer();
        std::unique_lock<std::mutex> lock(layer.mutex_);
        return layer.EnsureEyeOffsets(lock, layer.active_session_, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO_WITH_FOVEATED_INSET,
                                      time, 4);
    }
    static void EndPimaxDcs() {
        auto& layer = Layer();
        std::scoped_lock lock(layer.mutex_);
        layer.application_name_.clear();
        layer.runtime_name_.clear();
        layer.internal_view_space_ = XR_NULL_HANDLE;
        layer.active_primary_view_configuration_type_ = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
        layer.has_active_primary_view_configuration_ = false;
        layer.cached_depth_submission_geometry_.clear();
    }
    static void ConvergeVarjoDepth(double convergence) {
        auto& layer = Layer();
        std::scoped_lock lock(layer.mutex_);
        layer.resolved_settings_.depthxr.enabled = true;
        layer.resolved_settings_.depthxr.stereo_boost = 1.0;
        layer.resolved_settings_.depthxr.convergence = convergence;
    }
    // The foveation summary's submittedFocusFov: checked, mismatched, unlocated.
    static std::array<std::uint64_t, 3> VarjoSubmittedFocus() {
        auto& layer = Layer();
        std::scoped_lock lock(layer.mutex_);
        const auto& diagnostic = layer.varjo_native_foveation_diagnostic_;
        return {diagnostic.submitted_focus_checked, diagnostic.submitted_focus_mismatched,
                diagnostic.submitted_focus_unlocated};
    }
    static void EndVarjoNative() {
        auto& layer = Layer();
        std::scoped_lock lock(layer.mutex_);
        layer.resolved_settings_ = {};
        layer.quadviews_session_active_ = false;
        layer.varjo_compatible_quadviews_active_ = false;
        layer.varjo_native_foveation_diagnostic_ = {};
        layer.next_locate_views_ = nullptr;
        layer.next_end_frame_ = nullptr;
    }

    // After PrepareVarjoNative: `session` is the quad views session on a
    // Varjo runtime, whose swapchains' releases are deferred until the game's
    // xrEndFrame; `swapchain` is one of its swapchains, its calls reaching
    // the runtime as `xr`. Frame Generation's queue substitution is prepared
    // from `create` (a Direct3D 12 binding) as xrCreateSession prepares it.
    static bool DeferVarjoReleases(XrSession session, XrSwapchain swapchain, std::uint32_t image_count,
                                   const XrSessionCreateInfo* create, const FrameGenQueueSubstitution::Calls& xr) {
        auto& layer = Layer();
        std::scoped_lock lock(layer.mutex_);
        layer.active_session_ = session;
        layer.resolved_settings_session_ = session;
        layer.defer_quadviews_swapchain_releases_ = true;
        OpenXrLayer::SwapchainInfo& info = layer.tracked_swapchains_[swapchain];
        info = {};
        info.session = session;
        info.quadviews_session = true;
        info.image_count = image_count;
        layer.next_acquire_swapchain_image_ = xr.acquire;
        layer.next_wait_swapchain_image_ = xr.wait;
        layer.next_release_swapchain_image_ = xr.release;
        std::string note;
        return layer.framegen_queue_.Prepare(create, note, true) != create && layer.framegen_queue_.ShownLayersLazy();
    }
    // A frame of Frame Generation's shows `swapchain` in a layer it does not
    // capture, while it shows images of its own only (SubmitRuntimeFrame).
    static void ShowLayerLazily(XrSwapchain swapchain) {
        auto& layer = Layer();
        layer.framegen_queue_.Flush(swapchain, layer.FrameGenQueueCalls(), true);
    }
    static FrameGenQueueSubstitution::ShownLayerCounts ShownLayers() { return Layer().framegen_queue_.ShownLayers(); }
    static bool ShownLayersLazy() { return Layer().framegen_queue_.ShownLayersLazy(); }
    static bool QueueDiagnosticsEnabled() { return Layer().framegen_queue_diagnostics_; }
    static FrameGenQueueSubstitution& Queue() { return Layer().framegen_queue_; }
    static void ConfigureQueueDiagnostics(bool enabled, bool reset_rate = true) {
        auto& layer = Layer();
        layer.framegen_queue_diagnostics_ = enabled;
        if (reset_rate) layer.framegen_queue_diagnostics_next_ms_.store(0);
    }
    static XrResult SubmitRuntimeFrame(const XrFrameEndInfo* info) {
        return Layer().SubmitRuntimeFrame(XR_NULL_HANDLE, info);
    }
    // xrCreateSession through the layer's own hook with Frame Generation on
    // (no file is read), the runtime's being `create_session`. The settings
    // are put back after.
    static XrResult CreateFrameGenSession(const XrSessionCreateInfo* info, PFN_xrCreateSession create_session) {
        auto& layer = Layer();
        ConfigDocument previous;
        bool loaded = false;
        {
            std::scoped_lock lock(layer.mutex_);
            previous = layer.config_;
            loaded = layer.has_loaded_config_;
            layer.has_loaded_config_ = true;
            layer.config_ = {};
            layer.config_.core.enabled = true;
            layer.config_.framegen.enabled = true;
            layer.next_create_session_ = create_session;
        }
        XrSession session = XR_NULL_HANDLE;
        const XrResult result = layer.CreateSession(XR_NULL_HANDLE, info, &session);
        std::scoped_lock lock(layer.mutex_);
        layer.config_ = previous;
        layer.has_loaded_config_ = loaded;
        layer.next_create_session_ = nullptr;
        return result;
    }
    static void EndVarjoReleases(XrSwapchain swapchain) {
        auto& layer = Layer();
        layer.framegen_queue_.Reset();
        std::scoped_lock lock(layer.mutex_);
        layer.tracked_swapchains_.erase(swapchain);
        layer.defer_quadviews_swapchain_releases_ = false;
        layer.active_session_ = XR_NULL_HANDLE;
        layer.resolved_settings_session_ = XR_NULL_HANDLE;
        layer.next_acquire_swapchain_image_ = nullptr;
        layer.next_wait_swapchain_image_ = nullptr;
        layer.next_release_swapchain_image_ = nullptr;
    }
};

} // namespace depthxr

namespace {

void (*release_runtime_on_failure)() = nullptr;

void Expect(bool condition, const std::string& message) {
    if (!condition) {
        std::cerr << message << '\n';
        if (release_runtime_on_failure) release_runtime_on_failure();
        std::exit(1);
    }
}

enum class RuntimeCall { kWait, kBegin, kEnd };

// Models the OpenXR frame-call rules VectorXR depends on:
// - xrBeginFrame needs a completed xrWaitFrame (XR_ERROR_CALL_ORDER_INVALID
//   otherwise, with no state change) and returns XR_FRAME_DISCARDED when a
//   frame is already begun.
// - A second xrWaitFrame while a waited frame is still unbegun must block until
//   a begin (spec). The layer must never do that; it is counted as a violation
//   and failed immediately instead of deadlocking the test.
// - Optional interlock profile (PiOpenXR/Oculus/Varjo): a wait issued from a
//   thread other than the submitting thread completes only after a later
//   xrEndFrame, and xrBeginFrame is accepted before that wait completes.
// Injected failures can be one-shot or persistent, and can model a rejected
// begin/end that the runtime nevertheless consumed.
class FakeRuntime {
  public:
    FakeRuntime() : frame_thread_(std::this_thread::get_id()) {
        Expect(active_ == nullptr, "Only one fake runtime may be active at a time");
        active_ = this;
        release_runtime_on_failure = [] { Active().ReleaseAll(); };
    }

    ~FakeRuntime() {
        ReleaseAll();
        release_runtime_on_failure = nullptr;
        active_ = nullptr;
    }

    FakeRuntime(const FakeRuntime&) = delete;
    FakeRuntime& operator=(const FakeRuntime&) = delete;

    static XrResult XRAPI_CALL WaitFrame(XrSession,
                                         const XrFrameWaitInfo* frame_wait_info,
                                         XrFrameState* frame_state) {
        FakeRuntime& runtime = Active();
        std::unique_lock lock(runtime.mutex_);
        runtime.valid_structs_ = runtime.valid_structs_ && frame_wait_info && frame_state &&
                                 frame_wait_info->type == XR_TYPE_FRAME_WAIT_INFO &&
                                 frame_state->type == XR_TYPE_FRAME_STATE;
        runtime.calls_.push_back(RuntimeCall::kWait);
        const int wait_index = ++runtime.wait_entered_;
        if (runtime.wait_tokens_ > 0) {
            ++runtime.stacked_waits_;
            runtime.cv_.notify_all();
            return XR_ERROR_RUNTIME_FAILURE;
        }
        ++runtime.active_waits_;
        runtime.max_active_waits_ = std::max(runtime.max_active_waits_, runtime.active_waits_);
        runtime.cv_.notify_all();
        const bool interlocked = runtime.interlock_ && std::this_thread::get_id() != runtime.frame_thread_;
        const int end_mark = runtime.end_entered_;
        runtime.cv_.wait(lock, [&runtime, interlocked, end_mark, wait_index] {
            if (runtime.release_all_) return true;
            const bool released = runtime.wait_released_ ||
                                  (runtime.held_waits_ > 0 && wait_index > runtime.held_waits_);
            return released && (!interlocked || runtime.end_entered_ > end_mark);
        });
        const XrResult result = TakeResult(runtime.wait_result_, runtime.wait_failures_remaining_);
        if (XR_SUCCEEDED(result) && frame_state) {
            ++runtime.wait_tokens_;
            if (runtime.native_predictions_.size() < runtime.scripted_predictions_.size()) {
                const auto [time, period] = runtime.scripted_predictions_[runtime.native_predictions_.size()];
                runtime.next_display_time_ = time;
                runtime.display_period_ = period;
            } else {
                runtime.next_display_time_ += runtime.display_period_;
            }
            frame_state->predictedDisplayTime = runtime.next_display_time_;
            frame_state->predictedDisplayPeriod = runtime.display_period_;
            frame_state->shouldRender = XR_TRUE;
            runtime.native_predictions_.push_back(frame_state->predictedDisplayTime);
        }
        --runtime.active_waits_;
        ++runtime.wait_exited_;
        runtime.cv_.notify_all();
        return result;
    }

    static XrResult XRAPI_CALL BeginFrame(XrSession, const XrFrameBeginInfo* frame_begin_info) {
        FakeRuntime& runtime = Active();
        std::unique_lock lock(runtime.mutex_);
        runtime.valid_structs_ = runtime.valid_structs_ && frame_begin_info &&
                                 frame_begin_info->type == XR_TYPE_FRAME_BEGIN_INFO;
        runtime.calls_.push_back(RuntimeCall::kBegin);
        ++runtime.begin_calls_;
        runtime.cv_.notify_all();
        runtime.cv_.wait(lock, [&runtime] { return runtime.begin_released_ || runtime.release_all_; });
        if (!runtime.wait_tokens_ && !runtime.interlock_) {
            ++runtime.begin_rejections_;
            return XR_ERROR_CALL_ORDER_INVALID;
        }
        const bool discarded = runtime.frame_open_;
        const XrResult result = TakeResult(runtime.begin_result_, runtime.begin_failures_remaining_);
        if (XR_SUCCEEDED(result) || runtime.begin_failure_consumes_frame_) {
            if (runtime.wait_tokens_ > 0) --runtime.wait_tokens_;
            runtime.frame_open_ = true;
            runtime.previous_begun_ = runtime.current_begun_;
            runtime.current_begun_ = runtime.native_predictions_.empty() ? 0 : runtime.native_predictions_.back();
        }
        return XR_FAILED(result) ? result : discarded ? XR_FRAME_DISCARDED : result;
    }

    static XrResult XRAPI_CALL EndFrame(XrSession, const XrFrameEndInfo* frame_end_info) {
        FakeRuntime& runtime = Active();
        std::unique_lock lock(runtime.mutex_);
        runtime.valid_structs_ = runtime.valid_structs_ && frame_end_info &&
                                 frame_end_info->type == XR_TYPE_FRAME_END_INFO;
        runtime.calls_.push_back(RuntimeCall::kEnd);
        if (frame_end_info) runtime.submitted_predictions_.push_back(frame_end_info->displayTime);
        runtime.ended_in_predictions_.push_back(runtime.current_begun_);
        runtime.frame_thread_ = std::this_thread::get_id();
        ++runtime.end_entered_;
        runtime.cv_.notify_all();
        if (!runtime.frame_open_) {
            ++runtime.end_rejections_;
            return XR_ERROR_CALL_ORDER_INVALID;
        }
        const bool stale = runtime.reject_stale_ && frame_end_info &&
                           frame_end_info->displayTime < runtime.previous_begun_;
        if (stale) ++runtime.stale_rejections_;
        const XrResult result =
            stale ? XR_ERROR_TIME_INVALID : TakeResult(runtime.end_result_, runtime.end_failures_remaining_);
        if (XR_SUCCEEDED(result) || stale || runtime.end_failure_consumes_frame_) {
            runtime.frame_open_ = false;
        }
        if (runtime.release_wait_on_next_end_) {
            runtime.release_wait_on_next_end_ = false;
            runtime.wait_released_ = true;
        }
        if (XR_SUCCEEDED(result) && frame_end_info && frame_end_info->layerCount == 0) ++runtime.empty_ends_;
        runtime.cv_.notify_all();
        runtime.cv_.wait(lock, [&runtime] { return runtime.end_released_ || runtime.release_all_; });
        ++runtime.end_exited_;
        runtime.cv_.notify_all();
        return result;
    }

    // PiOpenXR/Oculus/Varjo profile: off-thread waits complete only after a
    // later submit, and begins are accepted before that wait completes.
    void InterlockOffThreadWaits() {
        std::scoped_lock lock(mutex_);
        interlock_ = true;
    }

    static XrResult XRAPI_CALL LocateViews(XrSession, const XrViewLocateInfo* info, XrViewState* state,
                                          std::uint32_t capacity, std::uint32_t* count, XrView* views) {
        auto& runtime = Active();
        std::scoped_lock lock(runtime.mutex_);
        runtime.located_predictions_.push_back(info->displayTime);
        *count = 2;
        if (capacity < 2) return capacity == 0 ? XR_SUCCESS : XR_ERROR_SIZE_INSUFFICIENT;
        state->viewStateFlags = XR_VIEW_STATE_POSITION_VALID_BIT | XR_VIEW_STATE_ORIENTATION_VALID_BIT;
        for (std::uint32_t i = 0; i < 2; ++i) {
            views[i] = {XR_TYPE_VIEW};
            views[i].pose.orientation.w = 1.0f;
            views[i].fov = {-0.7f, 0.7f, 0.7f, -0.7f};
        }
        return XR_SUCCESS;
    }

    void PredictionSequence(XrTime first, XrDuration period) {
        std::scoped_lock lock(mutex_);
        next_display_time_ = first - period;
        display_period_ = period;
    }

    void PredictionSequence(std::vector<std::pair<XrTime, XrDuration>> predictions) {
        std::scoped_lock lock(mutex_);
        scripted_predictions_ = std::move(predictions);
    }

    std::vector<XrTime> NativePredictions() const {
        std::scoped_lock lock(mutex_);
        return native_predictions_;
    }

    std::vector<XrTime> SubmittedPredictions() const {
        std::scoped_lock lock(mutex_);
        return submitted_predictions_;
    }

    // The prediction of the runtime frame open at each end (the frame it ends).
    std::vector<XrTime> EndedInPredictions() const {
        std::scoped_lock lock(mutex_);
        return ended_in_predictions_;
    }

    std::vector<XrTime> LocatedPredictions() const {
        std::scoped_lock lock(mutex_);
        return located_predictions_;
    }

    void BlockEnd() {
        std::scoped_lock lock(mutex_);
        end_released_ = false;
    }

    void BlockBegin() {
        std::scoped_lock lock(mutex_);
        begin_released_ = false;
    }

    void ReleaseBegin() {
        std::scoped_lock lock(mutex_);
        begin_released_ = true;
        cv_.notify_all();
    }

    bool WaitForBeginEntered(int count, std::chrono::milliseconds timeout = 2s) {
        std::unique_lock lock(mutex_);
        return cv_.wait_for(lock, timeout, [this, count] { return begin_calls_ >= count; });
    }

    void NoOpenFrame() { frame_open_ = false; }

    // Models another component consuming the waited frame behind our back.
    void DropWaitTokens() {
        std::scoped_lock lock(mutex_);
        wait_tokens_ = 0;
    }

    void ReleaseEnd() {
        std::scoped_lock lock(mutex_);
        end_released_ = true;
        cv_.notify_all();
    }

    void BlockWait() {
        std::scoped_lock lock(mutex_);
        wait_released_ = false;
    }

    void ReleaseWait() {
        std::scoped_lock lock(mutex_);
        wait_released_ = true;
        cv_.notify_all();
    }

    // Holds the first `count` waits until ReleaseWait; the ones after them
    // return as usual (a runtime that never lets one thread's wait go).
    void HoldFirstWaits(int count) {
        std::scoped_lock lock(mutex_);
        wait_released_ = false;
        held_waits_ = count;
    }

    void ReleaseWaitOnNextEnd() {
        std::scoped_lock lock(mutex_);
        release_wait_on_next_end_ = true;
    }

    void ReleaseAll() {
        std::scoped_lock lock(mutex_);
        end_released_ = true;
        wait_released_ = true;
        release_all_ = true;
        cv_.notify_all();
    }

    // count < 0: persistent; otherwise the next `count` calls fail.
    void SetEndResult(XrResult result, bool consumes_frame = false, int count = -1) {
        std::scoped_lock lock(mutex_);
        end_result_ = result;
        end_failure_consumes_frame_ = consumes_frame;
        end_failures_remaining_ = count;
    }

    void SetWaitResult(XrResult result, int count = -1) {
        std::scoped_lock lock(mutex_);
        wait_result_ = result;
        wait_failures_remaining_ = count;
    }

    void SetBeginResult(XrResult result, bool consumes_frame = false, int count = -1) {
        std::scoped_lock lock(mutex_);
        begin_result_ = result;
        begin_failure_consumes_frame_ = consumes_frame;
        begin_failures_remaining_ = count;
    }

    bool WaitForEndEntered(int count, std::chrono::milliseconds timeout = 2s) {
        std::unique_lock lock(mutex_);
        return cv_.wait_for(lock, timeout, [this, count] { return end_entered_ >= count; });
    }

    bool WaitForWaitEntered(int count, std::chrono::milliseconds timeout = 2s) {
        std::unique_lock lock(mutex_);
        return cv_.wait_for(lock, timeout, [this, count] { return wait_entered_ >= count; });
    }

    bool WaitForWaitExited(int count, std::chrono::milliseconds timeout = 2s) {
        std::unique_lock lock(mutex_);
        return cv_.wait_for(lock, timeout, [this, count] { return wait_exited_ >= count; });
    }

    int WaitCalls() const {
        std::scoped_lock lock(mutex_);
        return wait_entered_;
    }

    int BeginCalls() const {
        std::scoped_lock lock(mutex_);
        return begin_calls_;
    }

    int EndCalls() const {
        std::scoped_lock lock(mutex_);
        return end_entered_;
    }

    int EmptyEnds() const {
        std::scoped_lock lock(mutex_);
        return empty_ends_;
    }

    int BeginRejections() const {
        std::scoped_lock lock(mutex_);
        return begin_rejections_;
    }

    int EndRejections() const {
        std::scoped_lock lock(mutex_);
        return end_rejections_;
    }

    // SteamVR's measured rule (notes/steamvr-time-probe): an end whose
    // displayTime is older than the prediction of the frame begun before this
    // one fails with XR_ERROR_TIME_INVALID, and the frame is gone.
    void RejectStaleDisplayTimes() {
        std::scoped_lock lock(mutex_);
        reject_stale_ = true;
    }

    int StaleRejections() const {
        std::scoped_lock lock(mutex_);
        return stale_rejections_;
    }

    XrTime PreviousBegunPrediction() const {
        std::scoped_lock lock(mutex_);
        return previous_begun_;
    }

    XrTime CurrentBegunPrediction() const {
        std::scoped_lock lock(mutex_);
        return current_begun_;
    }

    int StackedWaits() const {
        std::scoped_lock lock(mutex_);
        return stacked_waits_;
    }

    int MaxConcurrentWaits() const {
        std::scoped_lock lock(mutex_);
        return max_active_waits_;
    }

    bool ValidStructs() const {
        std::scoped_lock lock(mutex_);
        return valid_structs_;
    }

    std::vector<RuntimeCall> Calls() const {
        std::scoped_lock lock(mutex_);
        return calls_;
    }

  private:
    static FakeRuntime& Active() {
        Expect(active_ != nullptr, "Fake runtime callback invoked without an active runtime");
        return *active_;
    }

    static XrResult TakeResult(XrResult configured, int& remaining) {
        if (XR_SUCCEEDED(configured) || remaining == 0) return XR_SUCCESS;
        if (remaining > 0) --remaining;
        return configured;
    }

    inline static FakeRuntime* active_{nullptr};
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::vector<RuntimeCall> calls_;
    std::vector<XrTime> native_predictions_, submitted_predictions_, located_predictions_, ended_in_predictions_;
    std::vector<std::pair<XrTime, XrDuration>> scripted_predictions_;
    std::thread::id frame_thread_;
    bool interlock_{false};
    bool end_released_{true};
    bool begin_released_{true};
    bool wait_released_{true};
    bool release_all_{false};
    bool release_wait_on_next_end_{false};
    int held_waits_{0};
    bool valid_structs_{true};
    bool frame_open_{true};
    bool reject_stale_{false};
    XrTime previous_begun_{0};
    XrTime current_begun_{0};
    int stale_rejections_{0};
    bool begin_failure_consumes_frame_{false};
    bool end_failure_consumes_frame_{false};
    int wait_tokens_{0};
    int wait_entered_{0};
    int wait_exited_{0};
    int begin_calls_{0};
    int begin_rejections_{0};
    int end_entered_{0};
    int end_exited_{0};
    int end_rejections_{0};
    int empty_ends_{0};
    int stacked_waits_{0};
    int active_waits_{0};
    int max_active_waits_{0};
    int wait_failures_remaining_{-1};
    int begin_failures_remaining_{-1};
    int end_failures_remaining_{-1};
    XrResult wait_result_{XR_SUCCESS};
    XrResult begin_result_{XR_SUCCESS};
    XrResult end_result_{XR_SUCCESS};
    XrTime next_display_time_{20'000'000'000};
    XrDuration display_period_{11'111'111};
};

class TurboHarness {
  public:
    TurboHarness(FakeRuntime& runtime, depthxr::TurboPacingMode mode) : runtime_(runtime) {
        depthxr::TurboFrameTestPeer::Prepare(mode,
                                             &FakeRuntime::WaitFrame,
                                             &FakeRuntime::BeginFrame,
                                             &FakeRuntime::EndFrame);
    }

    ~TurboHarness() {
        runtime_.ReleaseAll();
        depthxr::TurboFrameTestPeer::Cleanup();
    }

  private:
    FakeRuntime& runtime_;
};

XrSession TestSession() {
    return reinterpret_cast<XrSession>(static_cast<std::uintptr_t>(0x1234));
}

XrFrameEndInfo FrameEndInfo() {
    XrFrameEndInfo info{XR_TYPE_FRAME_END_INFO};
    info.displayTime = 20'000'000'000;
    info.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    return info;
}

XrResult AppWait(XrFrameState* state) {
    const XrFrameWaitInfo wait_info{XR_TYPE_FRAME_WAIT_INFO};
    return depthxr::TurboFrameTestPeer::Layer().WaitFrame(TestSession(), &wait_info, state);
}

XrResult AppBegin() {
    const XrFrameBeginInfo begin_info{XR_TYPE_FRAME_BEGIN_INFO};
    return depthxr::TurboFrameTestPeer::Layer().BeginFrame(TestSession(), &begin_info);
}

// --- Frame Generation through the layer hooks ------------------------------------

constexpr std::int64_t kFrameGenFormat = 29;
constexpr XrDuration kFrameGenPeriod = 11'111'111; // FakeRuntime::display_period_
std::uint64_t g_framegen_handles = 0x9000;

XrResult XRAPI_PTR FgFormats(XrSession, std::uint32_t capacity, std::uint32_t* count, std::int64_t* formats) {
    *count = 1;
    if (capacity) formats[0] = kFrameGenFormat;
    return XR_SUCCESS;
}
XrResult XRAPI_PTR FgCreate(XrSession, const XrSwapchainCreateInfo*, XrSwapchain* swapchain) {
    *swapchain = reinterpret_cast<XrSwapchain>(++g_framegen_handles);
    return XR_SUCCESS;
}
XrResult XRAPI_PTR FgDestroy(XrSwapchain) { return XR_SUCCESS; }
XrResult XRAPI_PTR FgImages(XrSwapchain, std::uint32_t, std::uint32_t* count, XrSwapchainImageBaseHeader*) {
    *count = 3;
    return XR_SUCCESS;
}
XrResult XRAPI_PTR FgAcquire(XrSwapchain, const XrSwapchainImageAcquireInfo*, std::uint32_t* index) {
    *index = 0;
    return XR_SUCCESS;
}
XrResult XRAPI_PTR FgWait(XrSwapchain, const XrSwapchainImageWaitInfo*) { return XR_SUCCESS; }
XrResult XRAPI_PTR FgRelease(XrSwapchain, const XrSwapchainImageReleaseInfo*) { return XR_SUCCESS; }

class FgGpu final : public depthxr::FrameGenGpu {
  public:
    explicit FgGpu(int* executes) : executes_(executes) {}
    const char* Name() const override { return "Fake"; }
    std::optional<depthxr::FrameGenOutputKind> Classify(std::int64_t format) const override {
        return format == kFrameGenFormat ? std::optional(depthxr::FrameGenOutputKind::kSrgb8) : std::nullopt;
    }
    std::vector<std::int64_t> OutputFormats(depthxr::FrameGenOutputKind) const override { return {kFrameGenFormat}; }
    XrSwapchainUsageFlags RequiredSourceUsage() const override { return 0; }
    XrSwapchainUsageFlags OutputUsage() const override { return XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT; }
    bool Track(XrSwapchain, PFN_xrEnumerateSwapchainImages, std::string&) override { return true; }
    void Forget(XrSwapchain) override {}
    bool Capture(std::size_t, const depthxr::FrameGenImage&, const depthxr::FrameGenViewRequest&,
                 depthxr::FrameGenFlowQuality, std::string&) override {
        return true;
    }
    bool WaitIdle() override { return true; }
    bool Execute(const std::vector<depthxr::FrameGenViewSubmission>& views, const depthxr::FrameGenTuning&,
                 depthxr::FrameGenExecuteResult& result, std::string&) override {
        ++*executes_;
        result.synthesized.assign(views.size(), true);
        return true;
    }
    void ResetHistory() override {}
    void Reset() override {}

  private:
    int* executes_;
};

bool WaitForSecondPollBlock() {
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (std::chrono::steady_clock::now() < deadline) {
        if (depthxr::TurboFrameTestPeer::Handoff().second_poll_blocks > 0) {
            return true;
        }
        std::this_thread::sleep_for(1ms);
    }
    return false;
}

void TestAsyncTogglePreservesQueuedFrame(bool experimental) {
    FakeRuntime runtime;
    TurboHarness harness(runtime, depthxr::TurboPacingMode::kAsync);
    if (experimental) depthxr::TurboFrameTestPeer::Experiment(true);
    const auto end_info = FrameEndInfo();
    Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_SUCCESS,
           "Toggle test could not establish async pacing");
    Expect(runtime.WaitForWaitExited(1), "Initial worker wait did not complete");
    XrFrameState state{XR_TYPE_FRAME_STATE};
    Expect(AppWait(&state) == XR_SUCCESS && XR_SUCCEEDED(AppBegin()),
           "First virtual frame failed");
    // A legal pipelined application can wait for N+1 before it submits N.
    // Its Begin(N+1) arrives AFTER Turbo is switched off and N is submitted.
    Expect(AppWait(&state) == XR_SUCCESS, "Queued app wait failed");
    for (int cycle = 0; cycle < 4; ++cycle) {
        Expect(runtime.WaitForWaitExited(1 + cycle * 2), "Previous runtime wait did not complete");
        depthxr::TurboFrameTestPeer::Toggle(false);
        runtime.BlockWait();
        const int before = runtime.WaitCalls();
        Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_SUCCESS,
               "Off transition violated runtime frame order");
        // Previously the pipeline was removed here: this forwarded a begin
        // without a completed runtime wait and returned -37 in MSFS and DCS.
        Expect(XR_SUCCEEDED(AppBegin()), "Queued begin lost its wait at the off transition");
        Expect(runtime.WaitForWaitEntered(before + 1), "Off transition lost runtime pacing ownership");
        auto next_wait = std::async(std::launch::async, [] {
            XrFrameState next{XR_TYPE_FRAME_STATE}; return AppWait(&next);
        });
        Expect(next_wait.wait_for(30ms) == std::future_status::timeout,
               "Turbo off still allowed the app to run ahead of the blocked runtime");
        runtime.ReleaseWait();
        Expect(next_wait.wait_for(2s) == std::future_status::ready && next_wait.get() == XR_SUCCESS,
               "Re-coupled wait did not resume");
        depthxr::TurboFrameTestPeer::Toggle(true);
        Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_SUCCESS,
               "On transition violated runtime frame order");
        Expect(XR_SUCCEEDED(AppBegin()) && AppWait(&state) == XR_SUCCESS,
               "Re-enabled pipeline lost its queued frame");
    }
    Expect(runtime.MaxConcurrentWaits() == 1, "Toggle duplicated a runtime wait");
}

// Suspension and disabling Turbo must remove the off-thread wait (it is what
// interlocks with submission on PiOpenXR/Oculus/Varjo) without forwarding a
// queued app Begin that has no runtime wait.
void TestAsyncReleaseHandsOverToFrameThread(bool disable_in_settings) {
    FakeRuntime runtime;
    TurboHarness harness(runtime, depthxr::TurboPacingMode::kAsync);
    const auto end_info = FrameEndInfo();
    Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_SUCCESS,
           "Release test could not establish async pacing");
    Expect(runtime.WaitForWaitExited(1), "Release test worker wait did not complete");
    XrFrameState state{XR_TYPE_FRAME_STATE};
    Expect(AppWait(&state) == XR_SUCCESS && XR_SUCCEEDED(AppBegin()), "Release test first virtual frame failed");
    Expect(AppWait(&state) == XR_SUCCESS, "Release test queued app wait failed");

    if (disable_in_settings) depthxr::TurboFrameTestPeer::ConfigureTurbo(false);
    else depthxr::TurboFrameTestPeer::Suspend();
    Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_SUCCESS,
           "Releasing async pacing violated runtime frame order");
    Expect(XR_SUCCEEDED(AppBegin()), "Queued begin lost its runtime wait when async pacing was released");
    Expect(depthxr::TurboFrameTestPeer::PacingMode() == depthxr::TurboPacingMode::kSequenced &&
               depthxr::TurboFrameTestPeer::SequencedState() == depthxr::TurboFrameTestPeer::ActiveState(),
           "Released async pacing did not hand its frame to frame-thread pacing");
    Expect(!depthxr::TurboFrameTestPeer::Handoff().wait_valid && !depthxr::TurboFrameTestPeer::Handoff().active,
           "Released async pacing left a worker wait or shield armed");

    Expect(AppWait(&state) == XR_SUCCESS, "Frame-thread pacing did not return the next app wait");
    Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_SUCCESS,
           "Frame-thread pacing submit failed after release");
    const std::vector<RuntimeCall> expected{
        RuntimeCall::kEnd, RuntimeCall::kWait,                      // async establishment + worker wait
        RuntimeCall::kBegin, RuntimeCall::kEnd, RuntimeCall::kWait, RuntimeCall::kBegin, // release frame
        RuntimeCall::kEnd, RuntimeCall::kWait, RuntimeCall::kBegin, // frame-thread steady state
    };
    Expect(runtime.Calls() == expected, "Released async pacing did not continue as End -> Wait -> Begin");
    Expect(runtime.MaxConcurrentWaits() == 1, "Release duplicated a runtime wait");
    depthxr::TurboFrameTestPeer::Cleanup();
    Expect(!depthxr::TurboFrameTestPeer::PacingResolved(),
           "A released session must re-resolve the configured strategy next session");
}

void TestAsyncRecoupleStallReleasesPipeline() {
    FakeRuntime runtime;
    runtime.InterlockOffThreadWaits();
    TurboHarness harness(runtime, depthxr::TurboPacingMode::kAsync);
    const auto end_info = FrameEndInfo();
    Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_SUCCESS &&
               runtime.WaitForWaitEntered(1), "Stall test could not establish async pacing");

    // Manual toggle-off keeps the async pipeline re-coupled. Its interlocked
    // worker wait stalls until this submit, which the runtime accepts.
    depthxr::TurboFrameTestPeer::Toggle(false);
    Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_SUCCESS,
           "Stall test toggle-off submit failed");
    Expect(runtime.WaitForWaitExited(1), "Interlocked worker wait did not release on submit");
    Expect(depthxr::TurboFrameTestPeer::PacingMode() == depthxr::TurboPacingMode::kAsync,
           "A manual toggle-off must keep the async pipeline until its wait retires");

    // Turbo being off must not keep the stall: the retired wait hands the
    // frame to frame-thread pacing.
    Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_SUCCESS,
           "Release after a re-coupled stall failed");
    Expect(depthxr::TurboFrameTestPeer::PacingMode() == depthxr::TurboPacingMode::kSequenced &&
               depthxr::TurboFrameTestPeer::SequencedState() == depthxr::TurboFrameTestPeer::ActiveState(),
           "A stalled re-coupled pipeline was not released to frame-thread pacing");
    const int waits = runtime.WaitCalls();
    Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_SUCCESS &&
               runtime.WaitCalls() == waits + 1 && !depthxr::TurboFrameTestPeer::Handoff().wait_valid,
           "Released pipeline launched another off-thread wait");
    Expect(runtime.MaxConcurrentWaits() == 1 && runtime.StackedWaits() == 0 && runtime.BeginRejections() == 0,
           "Stall release duplicated, stacked, or misordered a runtime wait");
}

void TestMetricsPauseFlushesWithoutAnotherFrame() {
    FakeRuntime runtime;
    TurboHarness harness(runtime, depthxr::TurboPacingMode::kAsync);
    const auto path = std::filesystem::temp_directory_path() /
        ("vectorxr-pause-test-" + std::to_string(GetCurrentProcessId()) + ".json");
    const char* old = std::getenv("VECTORXR_TURBO_METRICS_PATH");
    const std::string previous_path = old ? old : "";
    _putenv_s("VECTORXR_TURBO_METRICS_PATH", path.string().c_str());
    depthxr::TurboFrameTestPeer::ResetMetrics();
    depthxr::TurboFrameTestPeer::MetricsFrame(true);
    depthxr::TurboFrameTestPeer::MetricsFrame(true);
    depthxr::TurboFrameTestPeer::FlushMetrics();
    depthxr::TurboFrameTestPeer::WaitMetrics();
    auto sessions = depthxr::ReadTurboMetricsSessions(path);
    Expect(sessions.size() == 1 && sessions[0].live && sessions[0].buckets[0].frames == 1,
           "Initial capture snapshot was not live");
    const auto id = sessions[0].session_id;
    std::promise<void> release;
    depthxr::TurboFrameTestPeer::BlockMetricsWriter(release.get_future().share());
    depthxr::TurboFrameTestPeer::MetricsFrame(true);
    auto paused = std::async(std::launch::async, [] { depthxr::TurboFrameTestPeer::MetricsFrame(false); });
    Expect(paused.wait_for(100ms) == std::future_status::ready,
           "Pausing blocked on a busy metrics writer");
    paused.get();
    release.set_value();
    depthxr::TurboFrameTestPeer::WaitMetrics(); // No subsequent application frame.
    sessions = depthxr::ReadTurboMetricsSessions(path);
    Expect(sessions.size() == 1 && !sessions[0].live && sessions[0].buckets[0].frames == 2,
           "Pause lost the tail or left the session live");
    std::this_thread::sleep_for(10ms);
    depthxr::TurboFrameTestPeer::MetricsFrame(true);
    depthxr::TurboFrameTestPeer::WaitMetrics();
    sessions = depthxr::ReadTurboMetricsSessions(path);
    Expect(sessions[0].live && sessions[0].session_id == id && sessions[0].buckets[0].frames == 2,
           "Resume changed sessions, counted paused time, or failed to restore live status");
    depthxr::TurboFrameTestPeer::MetricsFrame(true);
    depthxr::TurboFrameTestPeer::MetricsFrame(false);
    depthxr::TurboFrameTestPeer::ResetMetrics();
    sessions = depthxr::ReadTurboMetricsSessions(path);
    Expect(!sessions[0].live && sessions[0].buckets[0].frames == 3,
           "Final shutdown was overwritten by a stale capture snapshot");
    std::filesystem::remove(path);
    _putenv_s("VECTORXR_TURBO_METRICS_PATH", previous_path.c_str());
}

void TestAsyncHandoffCoversEndFrameWindow() {
    FakeRuntime runtime;
    runtime.BlockEnd();
    TurboHarness harness(runtime, depthxr::TurboPacingMode::kAsync);
    const XrFrameEndInfo end_info = FrameEndInfo();

    auto end_result = std::async(std::launch::async, [&] {
        return depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info);
    });
    Expect(runtime.WaitForEndEntered(1), "Async establishment never entered runtime xrEndFrame");
    Expect(depthxr::TurboFrameTestPeer::Handoff().active,
           "Async handoff was not armed before runtime xrEndFrame");

    XrFrameState state{XR_TYPE_FRAME_STATE};
    Expect(AppWait(&state) == XR_SUCCESS, "Handoff-shielded app xrWaitFrame failed");
    Expect(XR_SUCCEEDED(AppBegin()), "Handoff-shielded app xrBeginFrame failed");
    Expect(runtime.WaitCalls() == 0 && runtime.BeginCalls() == 0,
           "An app frame call slipped through the pre-publication handoff shield");
    Expect(state.predictedDisplayTime > 10'000'000'000 &&
               state.predictedDisplayPeriod == 11'111'111,
           "Fabricated async frame timing was not monotonic and period-correct");

    runtime.ReleaseEnd();
    Expect(end_result.wait_for(2s) == std::future_status::ready && end_result.get() == XR_SUCCESS,
           "Async establishment xrEndFrame did not finish successfully");
    Expect(runtime.WaitForWaitExited(1), "Async worker did not complete its runtime xrWaitFrame");

    const auto handoff = depthxr::TurboFrameTestPeer::Handoff();
    Expect(runtime.EndCalls() == 1 && runtime.WaitCalls() == 1 && runtime.BeginCalls() == 0,
           "Async establishment did not submit exactly one End and one worker Wait");
    Expect(runtime.MaxConcurrentWaits() == 1,
           "Async establishment allowed concurrent downstream xrWaitFrame calls");
    Expect(handoff.armed == 1 && handoff.wait_intercepts == 1 &&
               handoff.begin_intercepts == 1 && handoff.cancellations == 0,
           "Async handoff diagnostics did not describe the protected window");
    Expect(runtime.ValidStructs(), "Layer sent malformed frame structures to the fake runtime");
}

void TestAsyncSecondPollWaitsForPublishedRuntimeWait() {
    FakeRuntime runtime;
    runtime.BlockEnd();
    runtime.BlockWait();
    TurboHarness harness(runtime, depthxr::TurboPacingMode::kAsync);
    const XrFrameEndInfo end_info = FrameEndInfo();

    auto end_result = std::async(std::launch::async, [&] {
        return depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info);
    });
    Expect(runtime.WaitForEndEntered(1), "Second-poll test never entered runtime xrEndFrame");

    XrFrameState first_state{XR_TYPE_FRAME_STATE};
    Expect(AppWait(&first_state) == XR_SUCCESS && XR_SUCCEEDED(AppBegin()),
           "First app poll was not fabricated during async handoff");

    auto second_wait = std::async(std::launch::async, [] {
        XrFrameState state{XR_TYPE_FRAME_STATE};
        return AppWait(&state);
    });
    Expect(WaitForSecondPollBlock(), "Second app poll did not block on handoff publication");
    Expect(second_wait.wait_for(30ms) == std::future_status::timeout,
           "Second app poll returned before the runtime wait was published");

    runtime.ReleaseEnd();
    Expect(runtime.WaitForWaitEntered(1), "Published async worker wait never reached the runtime");
    Expect(second_wait.wait_for(30ms) == std::future_status::timeout,
           "Second app poll returned before the published runtime wait completed");
    runtime.ReleaseWait();

    Expect(end_result.wait_for(2s) == std::future_status::ready && end_result.get() == XR_SUCCESS,
           "Second-poll test xrEndFrame did not complete");
    Expect(second_wait.wait_for(2s) == std::future_status::ready && second_wait.get() == XR_SUCCESS,
           "Second app poll did not resume after the runtime wait completed");
    const auto handoff = depthxr::TurboFrameTestPeer::Handoff();
    Expect(handoff.second_poll_blocks == 1 && runtime.WaitCalls() == 1 &&
               runtime.MaxConcurrentWaits() == 1,
           "Second-poll guard did not preserve the one-runtime-wait invariant");
}

void TestAsyncSubmitFailureCancelsHandoff() {
    // 1) Transient xrEndFrame failure with zero fabricated waits cancels the
    //    unpublished handoff cleanly.
    {
        FakeRuntime runtime;
        runtime.BlockEnd();
        runtime.SetEndResult(XR_ERROR_RUNTIME_FAILURE);
        TurboHarness harness(runtime, depthxr::TurboPacingMode::kAsync);
        const XrFrameEndInfo end_info = FrameEndInfo();

        auto end_result = std::async(std::launch::async, [&] {
            return depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info);
        });
        Expect(runtime.WaitForEndEntered(1), "Zero-fabricated failure test never entered runtime xrEndFrame");
        Expect(depthxr::TurboFrameTestPeer::Handoff().active,
               "Zero-fabricated failure test did not arm async handoff");
        runtime.ReleaseEnd();

        Expect(end_result.wait_for(2s) == std::future_status::ready &&
                   end_result.get() == XR_ERROR_RUNTIME_FAILURE,
               "Zero-fabricated runtime xrEndFrame failure was not returned");
        const auto handoff = depthxr::TurboFrameTestPeer::Handoff();
        Expect(!handoff.active && !handoff.wait_valid && handoff.cancellations == 1,
               "Failed submit with zero fabricated waits did not cancel handoff exactly once");
        Expect(runtime.WaitCalls() == 0, "Cancelled zero-fabricated handoff unexpectedly launched a worker wait");
    }

    // 2) Session-stopping error (XR_ERROR_SESSION_NOT_RUNNING) wakes blocked
    //    callers cleanly even after a fabricated wait was served.
    {
        FakeRuntime runtime;
        runtime.BlockEnd();
        runtime.SetEndResult(XR_ERROR_SESSION_NOT_RUNNING);
        TurboHarness harness(runtime, depthxr::TurboPacingMode::kAsync);
        const XrFrameEndInfo end_info = FrameEndInfo();

        auto end_result = std::async(std::launch::async, [&] {
            return depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info);
        });
        Expect(runtime.WaitForEndEntered(1), "Session-not-running test never entered runtime xrEndFrame");
        XrFrameState first_state{XR_TYPE_FRAME_STATE};
        Expect(AppWait(&first_state) == XR_SUCCESS && XR_SUCCEEDED(AppBegin()),
               "Session-not-running test did not intercept the first app frame calls");

        auto second_wait = std::async(std::launch::async, [] {
            XrFrameState state{XR_TYPE_FRAME_STATE};
            return AppWait(&state);
        });
        Expect(WaitForSecondPollBlock(), "Session-not-running test's second poll never waited for publication");
        runtime.ReleaseEnd();

        Expect(end_result.wait_for(2s) == std::future_status::ready &&
                   end_result.get() == XR_ERROR_SESSION_NOT_RUNNING,
               "XR_ERROR_SESSION_NOT_RUNNING was not returned to the application");
        Expect(second_wait.wait_for(2s) == std::future_status::ready && second_wait.get() == XR_SUCCESS,
               "Session-not-running cancellation did not wake the second app poll");
        const auto handoff = depthxr::TurboFrameTestPeer::Handoff();
        Expect(!handoff.active && !handoff.wait_valid && handoff.cancellations == 1,
               "Session-not-running submit did not cancel handoff cleanly");
        Expect(runtime.WaitCalls() == 1 && runtime.MaxConcurrentWaits() == 1,
               "Session-not-running cancellation duplicated or leaked a runtime wait");
    }

    // 3) Transient xrEndFrame failure AFTER a fabricated wait was served
    //    preserves fabricated-wait accounting (publishes the worker wait
    //    instead of cancelling the shield and stranding the fabricated frame).
    {
        FakeRuntime runtime;
        runtime.BlockEnd();
        runtime.SetEndResult(XR_ERROR_RUNTIME_FAILURE);
        TurboHarness harness(runtime, depthxr::TurboPacingMode::kAsync);
        const XrFrameEndInfo end_info = FrameEndInfo();

        auto end_result = std::async(std::launch::async, [&] {
            return depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info);
        });
        Expect(runtime.WaitForEndEntered(1), "Fabricated failure test never entered runtime xrEndFrame");
        XrFrameState first_state{XR_TYPE_FRAME_STATE};
        Expect(AppWait(&first_state) == XR_SUCCESS && XR_SUCCEEDED(AppBegin()),
               "Fabricated failure test did not intercept the first app frame calls");

        auto second_wait = std::async(std::launch::async, [] {
            XrFrameState state{XR_TYPE_FRAME_STATE};
            return AppWait(&state);
        });
        Expect(WaitForSecondPollBlock(), "Fabricated failure test's second poll never waited for publication");
        runtime.ReleaseEnd();

        Expect(end_result.wait_for(2s) == std::future_status::ready &&
                   end_result.get() == XR_ERROR_RUNTIME_FAILURE,
               "Runtime xrEndFrame failure was not returned to the application");
        Expect(second_wait.wait_for(2s) == std::future_status::ready && second_wait.get() == XR_SUCCESS,
               "Preserved handoff did not resume the second app poll after worker wait completed");
        const auto handoff = depthxr::TurboFrameTestPeer::Handoff();
        Expect(!handoff.active && handoff.wait_valid && handoff.cancellations == 0,
               "Failed submit after a fabricated wait must preserve shield accounting rather than cancelling");
        Expect(runtime.WaitCalls() == 1 && runtime.MaxConcurrentWaits() == 1,
               "Preserved handoff duplicated runtime waits");
    }
}

void TestSequencedHandshakeAndSteadyStateOrdering() {
    FakeRuntime runtime;
    TurboHarness harness(runtime, depthxr::TurboPacingMode::kSequenced);
    const XrFrameEndInfo end_info = FrameEndInfo();

    Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_SUCCESS,
           "Sequenced establishment submit failed");
    Expect(depthxr::TurboFrameTestPeer::SequencedState() ==
               depthxr::TurboFrameTestPeer::EngagingState(),
           "Sequenced mode did not enter its app-wait handshake");

    XrFrameState handshake_state{XR_TYPE_FRAME_STATE};
    Expect(AppWait(&handshake_state) == XR_SUCCESS && XR_SUCCEEDED(AppBegin()),
           "Sequenced establishment did not pass the app's wait/begin through");
    Expect(depthxr::TurboFrameTestPeer::SequencedState() ==
               depthxr::TurboFrameTestPeer::ActiveState(),
           "Sequenced handshake did not activate the persistent interception shield");

    Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_SUCCESS,
           "Sequenced steady-state submit failed");
    Expect(runtime.EndCalls() == 2 && runtime.WaitCalls() == 2 && runtime.BeginCalls() == 2,
           "Sequenced runtime did not receive one wait/begin pair after each applicable submit");

    const int waits_before_app_poll = runtime.WaitCalls();
    const int begins_before_app_poll = runtime.BeginCalls();
    XrFrameState fabricated_state{XR_TYPE_FRAME_STATE};
    Expect(AppWait(&fabricated_state) == XR_SUCCESS && XR_SUCCEEDED(AppBegin()),
           "Sequenced steady-state app frame calls were not fabricated");
    Expect(runtime.WaitCalls() == waits_before_app_poll &&
               runtime.BeginCalls() == begins_before_app_poll,
           "Sequenced steady-state app calls escaped the interception shield");

    const std::vector<RuntimeCall> expected{
        RuntimeCall::kEnd,
        RuntimeCall::kWait,
        RuntimeCall::kBegin,
        RuntimeCall::kEnd,
        RuntimeCall::kWait,
        RuntimeCall::kBegin,
    };
    Expect(runtime.Calls() == expected,
           "Sequenced runtime ordering was not End -> Wait -> Begin in steady state");
    Expect(runtime.MaxConcurrentWaits() == 1 && runtime.ValidStructs(),
           "Sequenced mode duplicated a runtime wait or sent malformed frame structures");
    depthxr::TurboFrameTestPeer::StalePrediction();
    XrFrameState stale_state{XR_TYPE_FRAME_STATE};
    Expect(AppWait(&stale_state) == XR_SUCCESS && stale_state.predictedDisplayTime == 20'000'000'001,
           "Cached prediction should use the minimum monotonic correction, not add a refresh period");
    Expect(stale_state.predictedDisplayPeriod == 11'111'111 && stale_state.shouldRender == XR_TRUE,
           "Prediction correction must retain runtime period and shouldRender");
}

// SteamVR (notes/steamvr-time-probe): an end older than the prediction of the
// runtime frame begun before it is rejected and the frame lost. The layer raises
// such a time to that floor instead.
void TestStaleDisplayTimeRaisedToRuntimeFloor() {
    FakeRuntime runtime;
    runtime.RejectStaleDisplayTimes();
    TurboHarness harness(runtime, depthxr::TurboPacingMode::kSequenced);
    auto end = FrameEndInfo();
    Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end) == XR_SUCCESS,
           "Stale-time establishment submit failed");
    XrFrameState state{XR_TYPE_FRAME_STATE};
    Expect(AppWait(&state) == XR_SUCCESS && XR_SUCCEEDED(AppBegin()), "Stale-time handshake failed");
    const XrTime first = state.predictedDisplayTime;
    end.displayTime = first;
    Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end) == XR_SUCCESS &&
               runtime.SubmittedPredictions().back() == first,
           "A current display time must reach the runtime unchanged");

    Expect(AppWait(&state) == XR_SUCCESS && XR_SUCCEEDED(AppBegin()), "Stale-time app frame failed");
    const XrTime floor = runtime.PreviousBegunPrediction();
    end.displayTime = floor - 11'111'111;
    Expect(floor == first && end.displayTime < floor, "The fake runtime's floor is not the previous frame's");
    Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end) == XR_SUCCESS,
           "A display time older than the previous runtime frame must be raised, not rejected");
    Expect(runtime.SubmittedPredictions().back() == floor && runtime.StaleRejections() == 0,
           "The raised display time must be the previous runtime frame's prediction");

    Expect(AppWait(&state) == XR_SUCCESS && XR_SUCCEEDED(AppBegin()), "Post-raise app frame failed");
    end.displayTime = state.predictedDisplayTime;
    Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end) == XR_SUCCESS &&
               runtime.SubmittedPredictions().back() == state.predictedDisplayTime,
           "Frames after a raise must pass through unchanged");
}

// A runtime clock that steps back (Varjo after a stall): the floor never rises
// above the ending frame's own prediction, so an end at it is never raised.
void TestRuntimeFloorNeverAboveOwnPrediction() {
    constexpr XrTime t = 30'000'000'000;
    constexpr XrTime back = t - 5'000'000;
    FakeRuntime runtime;
    runtime.PredictionSequence({{t, 11'111'111}, {back, 11'111'111}, {back + 11'111'111, 11'111'111}});
    TurboHarness harness(runtime, depthxr::TurboPacingMode::kSequenced);
    auto end = FrameEndInfo();
    Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end) == XR_SUCCESS,
           "Backward-clock establishment submit failed");
    XrFrameState state{XR_TYPE_FRAME_STATE};
    Expect(AppWait(&state) == XR_SUCCESS && XR_SUCCEEDED(AppBegin()) && state.predictedDisplayTime == t,
           "Backward-clock handshake failed");
    end.displayTime = t;
    Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end) == XR_SUCCESS,
           "Backward-clock first frame failed");
    Expect(runtime.NativePredictions().back() == back, "The runtime's prediction did not step back");
    Expect(AppWait(&state) == XR_SUCCESS && XR_SUCCEEDED(AppBegin()), "Backward-clock app frame failed");
    end.displayTime = back;
    Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end) == XR_SUCCESS &&
               runtime.SubmittedPredictions().back() == back,
           "An end at its own runtime frame's prediction must not be raised after the clock stepped back");
}

// The SteamVR field fault (DCS, sequenced): the app polls while the post-submit
// runtime wait is still in flight. It must get the prediction that wait returns,
// not the cached one a frame older, which SteamVR rejects when the frame ends.
void TestSequencedPollDuringRuntimeWaitGetsNextPrediction() {
    constexpr XrTime t = 19'381'688'851'000;
    constexpr XrDuration period = 8'333'400;
    FakeRuntime runtime;
    runtime.RejectStaleDisplayTimes();
    runtime.PredictionSequence(t, period);
    TurboHarness harness(runtime, depthxr::TurboPacingMode::kSequenced);
    auto end = FrameEndInfo();
    Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end) == XR_SUCCESS,
           "Overlap establishment submit failed");
    XrFrameState state{XR_TYPE_FRAME_STATE};
    Expect(AppWait(&state) == XR_SUCCESS && XR_SUCCEEDED(AppBegin()) && state.predictedDisplayTime == t,
           "Overlap handshake failed");

    // Hold the post-submit runtime wait, as SteamVR does until its next refresh.
    runtime.BlockWait();
    end.displayTime = t;
    const int waits = runtime.WaitCalls();
    std::atomic<XrResult> submit{XR_ERROR_RUNTIME_FAILURE};
    std::thread frame([&] { submit = depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end); });
    const bool entered = runtime.WaitForWaitEntered(waits + 1);
    XrFrameState overlapped{XR_TYPE_FRAME_STATE};
    const XrResult overlapped_result = entered ? AppWait(&overlapped) : XR_ERROR_RUNTIME_FAILURE;
    runtime.ReleaseWait();
    frame.join();
    Expect(entered && submit == XR_SUCCESS && overlapped_result == XR_SUCCESS,
           "The overlapping app wait or its submit failed");
    Expect(overlapped.predictedDisplayTime == t + period && runtime.NativePredictions().back() == t + period,
           "An app wait overlapping the runtime wait must get the prediction that wait returns");

    Expect(XR_SUCCEEDED(AppBegin()), "Overlapped app begin failed");
    auto overlapped_end = FrameEndInfo();
    overlapped_end.displayTime = overlapped.predictedDisplayTime;
    Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &overlapped_end) == XR_SUCCESS &&
               runtime.SubmittedPredictions().back() == t + period && runtime.StaleRejections() == 0,
           "The overlapped frame must be accepted as predicted, without a raise");
}

// Async pacing: each app end begins the pending runtime wait's frame, so an app
// frame ends in the runtime frame after those of the app frames still unended
// when it waited. DCS waits one or two frames ahead of the thread that ends
// them (Oct 27 SteamVR flight): handed the cached prediction, its frames were
// a frame early, and two ahead older than SteamVR's floor (raised a period).
void TestAsyncAppFramesTargetTheirRuntimeFrame() {
    FakeRuntime runtime;
    runtime.RejectStaleDisplayTimes();
    TurboHarness harness(runtime, depthxr::TurboPacingMode::kAsync);
    auto end = FrameEndInfo();
    Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end) == XR_SUCCESS &&
               depthxr::TurboFrameTestPeer::WaitForAsyncPrediction(),
           "Target-frame establishment did not publish its runtime wait");
    std::deque<XrTime> waited;
    const auto wait = [&] {
        XrFrameState state{XR_TYPE_FRAME_STATE};
        Expect(AppWait(&state) == XR_SUCCESS && state.shouldRender, "Target-frame app wait failed");
        waited.push_back(state.predictedDisplayTime);
    };
    // Ends the oldest waited frame; returns how far its time is past the
    // prediction of the runtime frame it ended in.
    const auto finish = [&](bool settle = true) {
        const XrTime time = waited.front();
        waited.pop_front();
        Expect(XR_SUCCEEDED(AppBegin()), "Target-frame app begin failed");
        end.displayTime = time;
        Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end) == XR_SUCCESS &&
                   (!settle || depthxr::TurboFrameTestPeer::WaitForAsyncPrediction()),
               "Target-frame submit failed");
        Expect(runtime.SubmittedPredictions().back() == time && runtime.StaleRejections() == 0,
               "An app frame's display time had to be raised to the runtime's floor");
        return time - runtime.CurrentBegunPrediction();
    };

    wait();
    Expect(finish() == 0, "A frame waited after the previous one ended must target the pending wait's frame");
    for (int ahead = 1; ahead <= 2; ++ahead) {
        for (int frame = 0; frame <= ahead; ++frame) wait();
        for (int frame = 0; frame <= ahead; ++frame)
            Expect(finish() == 0, "A frame waited " + std::to_string(frame) +
                                      " ahead must target the runtime frame it ends in");
    }
    // Steady state one ahead, as DCS mostly runs.
    wait();
    for (int frame = 0; frame < 4; ++frame) {
        wait();
        Expect(finish() == 0, "A frame waited one ahead must target the runtime frame it ends in");
    }
    Expect(finish() == 0, "The last frame one ahead must target the runtime frame it ends in");

    // A runtime holding its wait (PiOpenXR until its refresh): a wait still
    // pending is a frame further.
    wait();
    runtime.BlockWait();
    const int waits = runtime.WaitCalls();
    finish(false);
    Expect(runtime.WaitForWaitEntered(waits + 1), "The held runtime wait did not start");
    wait();
    runtime.ReleaseWait();
    Expect(depthxr::TurboFrameTestPeer::WaitForAsyncPrediction() && finish() == 0,
           "A frame waited while the runtime holds its wait must target the frame that wait opens");

    // An app polling twice for one frame abandons the first: the next frame
    // may lead by a period, but the lead must not build up.
    for (int repeat = 0; repeat < 3; ++repeat) {
        wait();
        Expect(XR_SUCCEEDED(AppBegin()), "Abandoned app begin failed");
        waited.pop_front();
        wait();
        const XrDuration lead = finish();
        Expect(lead >= 0 && lead <= 11'111'111, "An abandoned frame must lead the next by a period at most");
        // That frame's time was handed out already: the next is a step past it.
        wait();
        const XrDuration bump = finish();
        Expect(bump >= 0 && bump < 1'000, "The frame after an abandoned one must not lead its runtime frame");
        wait();
        Expect(finish() == 0, "Frames after an abandoned one must target their runtime frame again");
    }
}

// An app that shows its own display times instead of the handed-out ones and
// abandons frames: its ends cannot say which frames are left, so abandoned
// ones must not build up into frames predicted ahead of their runtime frame.
void TestAsyncUnechoedAbandonedFramesDoNotLead() {
    FakeRuntime runtime;
    runtime.RejectStaleDisplayTimes();
    TurboHarness harness(runtime, depthxr::TurboPacingMode::kAsync);
    auto end = FrameEndInfo();
    Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end) == XR_SUCCESS &&
               depthxr::TurboFrameTestPeer::WaitForAsyncPrediction(),
           "Unechoed establishment did not publish its runtime wait");
    for (int repeat = 0; repeat < 6; ++repeat) {
        XrFrameState abandoned{XR_TYPE_FRAME_STATE};
        Expect(AppWait(&abandoned) == XR_SUCCESS && XR_SUCCEEDED(AppBegin()), "Unechoed abandoned frame failed");
        XrFrameState state{XR_TYPE_FRAME_STATE};
        Expect(AppWait(&state) == XR_SUCCESS && XR_SUCCEEDED(AppBegin()), "Unechoed app frame failed");
        end.displayTime = state.predictedDisplayTime + 1;
        Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end) == XR_SUCCESS &&
                   depthxr::TurboFrameTestPeer::WaitForAsyncPrediction(),
               "Unechoed submit failed");
        const XrDuration lead = state.predictedDisplayTime - runtime.CurrentBegunPrediction();
        Expect(lead <= 11'111'111 && (repeat == 0 || lead < 1'000),
               "Abandoned unechoed frames built up a lead of " + std::to_string(lead) + " ns");
    }
}

// The DCS shape on real threads: a main thread waits up to two frames ahead of a
// render thread that begins and ends them. No frame may need a raise, nor lead
// the runtime frame it ends in.
void TestAsyncTwoThreadFramesNeedNoRaise() {
    FakeRuntime runtime;
    runtime.RejectStaleDisplayTimes();
    TurboHarness harness(runtime, depthxr::TurboPacingMode::kAsync);
    auto end = FrameEndInfo();
    Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end) == XR_SUCCESS &&
               depthxr::TurboFrameTestPeer::WaitForAsyncPrediction(),
           "Two-thread establishment did not publish its runtime wait");
    constexpr int kFrames = 150;
    constexpr int kInFlight = 3; // waited and not yet ended, the newest included
    std::mutex mutex;
    std::condition_variable cv;
    std::deque<XrTime> waited;
    int in_flight = 0;
    std::atomic<bool> wait_failed{false};
    std::thread main_thread([&] {
        for (int frame = 0; frame < kFrames; ++frame) {
            {
                std::unique_lock lock(mutex);
                cv.wait(lock, [&] { return in_flight < kInFlight; });
                ++in_flight;
            }
            XrFrameState state{XR_TYPE_FRAME_STATE};
            if (AppWait(&state) != XR_SUCCESS || !state.shouldRender) wait_failed = true;
            if (frame % 3 == 0) std::this_thread::sleep_for(1ms);
            {
                std::scoped_lock lock(mutex);
                waited.push_back(state.predictedDisplayTime);
            }
            cv.notify_all();
        }
    });
    int raises = 0, leads = 0;
    for (int frame = 0; frame < kFrames && !wait_failed; ++frame) {
        XrTime time = 0;
        {
            std::unique_lock lock(mutex);
            cv.wait(lock, [&] { return !waited.empty(); });
            time = waited.front();
            waited.pop_front();
        }
        Expect(XR_SUCCEEDED(AppBegin()), "Two-thread app begin failed");
        if (frame % 2 == 0) std::this_thread::sleep_for(1ms);
        end.displayTime = time;
        Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end) == XR_SUCCESS,
               "Two-thread submit failed");
        if (runtime.SubmittedPredictions().back() != time) ++raises;
        if (time > runtime.CurrentBegunPrediction()) ++leads;
        {
            std::scoped_lock lock(mutex);
            --in_flight;
        }
        cv.notify_all();
    }
    main_thread.join();
    Expect(!wait_failed && runtime.StaleRejections() == 0, "A two-thread app frame failed or was rejected");
    Expect(raises == 0 && leads == 0, "Two-thread frames needed " + std::to_string(raises) + " raises and led " +
                                          std::to_string(leads) + " runtime frames");
}

// Sequenced pacing, the async rule (0.20.1): the frame thread's wait+begin
// after each app end opens the next runtime frame, so an app frame waited with
// frames still unended ends that many frames after the cached prediction. DCS
// on Pimax sequenced (Oct 29 S4 flight) had ~24% of its frames raised by a
// whole period: the main thread waits ahead of the render thread.
void TestSequencedAppFramesTargetTheirRuntimeFrame() {
    FakeRuntime runtime;
    runtime.RejectStaleDisplayTimes();
    TurboHarness harness(runtime, depthxr::TurboPacingMode::kSequenced);
    auto end = FrameEndInfo();
    Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end) == XR_SUCCESS,
           "Sequenced target-frame establishment submit failed");
    XrFrameState handshake{XR_TYPE_FRAME_STATE};
    Expect(AppWait(&handshake) == XR_SUCCESS && XR_SUCCEEDED(AppBegin()), "Sequenced target-frame handshake failed");
    end.displayTime = handshake.predictedDisplayTime;
    Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end) == XR_SUCCESS,
           "Sequenced target-frame first steady submit failed");
    std::deque<XrTime> waited;
    const auto wait = [&] {
        XrFrameState state{XR_TYPE_FRAME_STATE};
        Expect(AppWait(&state) == XR_SUCCESS && state.shouldRender, "Sequenced target-frame app wait failed");
        waited.push_back(state.predictedDisplayTime);
    };
    // Ends the oldest waited frame; returns how far its time is past the
    // prediction of the runtime frame it ended in.
    const auto finish = [&] {
        const XrTime time = waited.front();
        waited.pop_front();
        Expect(XR_SUCCEEDED(AppBegin()), "Sequenced target-frame app begin failed");
        end.displayTime = time;
        Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end) == XR_SUCCESS,
               "Sequenced target-frame submit failed");
        Expect(runtime.SubmittedPredictions().back() == time && runtime.StaleRejections() == 0,
               "A sequenced app frame's display time had to be raised to the runtime's floor");
        return time - runtime.EndedInPredictions().back();
    };

    wait();
    Expect(finish() == 0, "A frame waited after the previous one ended must target the next runtime frame");
    for (int ahead = 1; ahead <= 2; ++ahead) {
        for (int frame = 0; frame <= ahead; ++frame) wait();
        for (int frame = 0; frame <= ahead; ++frame) {
            const XrDuration miss = finish();
            Expect(miss == 0, "A sequenced frame waited with " + std::to_string(ahead) +
                                  " ahead missed its runtime frame by " + std::to_string(miss) + " ns");
        }
    }
    // Steady state one ahead, as DCS mostly runs.
    wait();
    for (int frame = 0; frame < 4; ++frame) {
        wait();
        Expect(finish() == 0, "A sequenced frame waited one ahead must target the runtime frame it ends in");
    }
    Expect(finish() == 0, "The last sequenced frame one ahead must target the runtime frame it ends in");
    Expect(runtime.MaxConcurrentWaits() == 1 && runtime.EndRejections() == 0 && runtime.ValidStructs(),
           "Sequenced target-frame pacing broke runtime frame order");
}

// The DCS shape on real threads under sequenced pacing: a main thread waits up
// to two frames ahead of a render thread that begins and ends them. No frame
// may need a raise, lead the runtime frame it ends in, or fall short of it.
void TestSequencedTwoThreadFramesNeedNoRaise() {
    FakeRuntime runtime;
    runtime.RejectStaleDisplayTimes();
    TurboHarness harness(runtime, depthxr::TurboPacingMode::kSequenced);
    auto end = FrameEndInfo();
    Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end) == XR_SUCCESS,
           "Sequenced two-thread establishment submit failed");
    XrFrameState handshake{XR_TYPE_FRAME_STATE};
    Expect(AppWait(&handshake) == XR_SUCCESS && XR_SUCCEEDED(AppBegin()), "Sequenced two-thread handshake failed");
    end.displayTime = handshake.predictedDisplayTime;
    Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end) == XR_SUCCESS,
           "Sequenced two-thread first steady submit failed");
    constexpr int kFrames = 150;
    constexpr int kInFlight = 3; // waited and not yet ended, the newest included
    std::mutex mutex;
    std::condition_variable cv;
    std::deque<XrTime> waited;
    int in_flight = 0;
    std::atomic<bool> wait_failed{false};
    std::thread main_thread([&] {
        for (int frame = 0; frame < kFrames; ++frame) {
            {
                std::unique_lock lock(mutex);
                cv.wait(lock, [&] { return in_flight < kInFlight; });
                ++in_flight;
            }
            XrFrameState state{XR_TYPE_FRAME_STATE};
            if (AppWait(&state) != XR_SUCCESS || !state.shouldRender) wait_failed = true;
            if (frame % 3 == 0) std::this_thread::sleep_for(1ms);
            {
                std::scoped_lock lock(mutex);
                waited.push_back(state.predictedDisplayTime);
            }
            cv.notify_all();
        }
    });
    int raises = 0, leads = 0, early = 0;
    for (int frame = 0; frame < kFrames && !wait_failed; ++frame) {
        XrTime time = 0;
        {
            std::unique_lock lock(mutex);
            cv.wait(lock, [&] { return !waited.empty(); });
            time = waited.front();
            waited.pop_front();
        }
        Expect(XR_SUCCEEDED(AppBegin()), "Sequenced two-thread app begin failed");
        if (frame % 2 == 0) std::this_thread::sleep_for(1ms);
        end.displayTime = time;
        Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end) == XR_SUCCESS,
               "Sequenced two-thread submit failed");
        if (runtime.SubmittedPredictions().back() != time) ++raises;
        const XrTime ended_in = runtime.EndedInPredictions().back();
        if (time > ended_in) ++leads;
        if (time < ended_in) ++early;
        {
            std::scoped_lock lock(mutex);
            --in_flight;
        }
        cv.notify_all();
    }
    main_thread.join();
    Expect(!wait_failed && runtime.StaleRejections() == 0, "A sequenced two-thread app frame failed or was rejected");
    Expect(raises == 0 && leads == 0 && early == 0,
           "Sequenced two-thread frames needed " + std::to_string(raises) + " raises, led " + std::to_string(leads) +
               " and fell short of " + std::to_string(early) + " runtime frames");
    Expect(runtime.MaxConcurrentWaits() == 1 && runtime.EndRejections() == 0,
           "Sequenced two-thread pacing duplicated a runtime wait or broke frame order");
}

// The detector on scripted times (no OS scheduling): OpenXR Toolkit's Turbo
// above (a pool thread waits as each end returns, begin right before the
// next end) with the misses a busy PC gives it, against games that are not
// it. `frame` scripts one frame's calls, `at` running on in microseconds.
void TestUpstreamTurboDetectorWindow() {
    using Detector = depthxr::UpstreamTurboDetector;
    using Clock = Detector::Clock;
    std::thread pool_a([] {}), pool_b([] {}), sim([] {});
    const std::thread::id a = pool_a.get_id(), b = pool_b.get_id(), game_sim = sim.get_id();
    pool_a.join();
    pool_b.join();
    sim.join();
    const std::thread::id end_thread = std::this_thread::get_id();

    struct Frame {
        std::thread::id wait_thread;
        int wait_after_end_us;  // from the last end's return to the wait
        int begin_before_end_us; // from the begin to the end
    };
    // Frames until the detector first answers true (0: never, in `frames`).
    const auto run = [&](bool toolkit_above, int frames, auto frame_of) {
        Detector detector;
        Clock::time_point at = Clock::time_point{} + std::chrono::seconds(1);
        detector.EndReturned(at);
        for (int i = 1; i <= frames; ++i) {
            const Frame frame = frame_of(i);
            at += std::chrono::microseconds(frame.wait_after_end_us);
            detector.Wait(frame.wait_thread, at);
            at += std::chrono::microseconds(10'000 - frame.wait_after_end_us); // the game renders
            detector.Begin(at);
            at += std::chrono::microseconds(frame.begin_before_end_us);
            if (detector.End(end_thread, at, toolkit_above)) {
                return i;
            }
            at += std::chrono::microseconds(500); // the runtime's xrEndFrame
            detector.EndReturned(at);
        }
        return 0;
    };
    const auto toolkit = [&](int i) { return Frame{i % 2 ? a : b, 200, 50}; };
    // Every 15th pool wait starts 4 ms late (the reviewer's reproduction), and
    // every 20th begin is preempted 2 ms before its end.
    const auto toolkit_jitter = [&](int i) {
        Frame frame = toolkit(i);
        if (i % 15 == 0) frame.wait_after_end_us = 4'200;
        if (i % 20 == 0) frame.begin_before_end_us = 2'000;
        return frame;
    };
    // A busy PC: one frame in four misses a window.
    const auto toolkit_busy = [&](int i) {
        Frame frame = toolkit(i);
        if (i % 4 == 0) frame.wait_after_end_us = 6'000;
        return frame;
    };
    const auto dcs = [&](int) { return Frame{game_sim, 200, 8'000}; };
    // A game rendering on two threads whose begin lands near its end on half
    // its frames (short frames on its render thread).
    const auto two_thread_game = [&](int i) { return Frame{game_sim, 200, i % 2 ? 300 : 6'000}; };
    const auto single_thread = [&](int) { return Frame{end_thread, 200, 50}; };

    Expect(run(true, 60, toolkit) == 60 && run(false, 60, toolkit) == 60,
           "Toolkit's Turbo above must be seen at the end of the first window");
    Expect(run(true, 60, toolkit_jitter) == 60,
           "Toolkit's Turbo above must be seen through periodic pool-thread and begin delays");
    Expect(run(false, 60, toolkit_jitter) == 60,
           "A few late frames must not hide the pattern with no layer known above either");
    Expect(run(true, 120, toolkit_busy) == 60,
           "With OpenXR Toolkit known above, a quarter of the frames late must not hide its Turbo");
    Expect(run(false, 300, toolkit_busy) == 0,
           "With no layer known above, a pattern that holds on only three frames in four must not be taken");
    for (const bool above : {true, false}) {
        Expect(run(above, 300, dcs) == 0, "A game that renders between its begin and end must keep Turbo");
        Expect(run(above, 300, two_thread_game) == 0,
               "A two-thread game whose begin sometimes lands near its end must keep Turbo");
        Expect(run(above, 300, single_thread) == 0, "A game that waits on its frame thread must keep Turbo");
    }
    // The window slides: a game's first frames (loading, no pattern) do not
    // keep a Toolkit pipeline from being seen later.
    Expect(run(true, 200, [&](int i) { return i <= 100 ? dcs(i) : toolkit(i); }) == 142,
           "The pattern must be seen once a whole window of it has passed");

    Detector detector;
    Clock::time_point at = Clock::time_point{} + std::chrono::seconds(1);
    for (int i = 0; i < 60; ++i) {
        detector.EndReturned(at);
        detector.Wait(a, at += 100us);
        detector.Begin(at += 10ms);
        detector.End(end_thread, at += 50us, true);
        at += 500us;
    }
    Expect(detector.Seen(), "The scripted Toolkit session must be seen");
    detector.End(end_thread, at += 10ms, true);
    Expect(detector.Seen(), "Once seen, the pattern stays seen for the session");
    detector.Reset();
    Expect(!detector.Seen() && detector.Frames() == 0, "A session's end must forget the pattern");
}

// OpenXR Toolkit's Turbo mode above VectorXR (its layer.cpp xrEndFrame): as
// each xrEndFrame returns it calls xrWaitFrame on a pool thread, and calls
// xrBeginFrame right before the next xrEndFrame. VectorXR's Turbo stacked on
// it would pipeline the frames twice: it sees the pattern and stands aside,
// letting its engaged pipeline go, through the scheduling delays of a busy
// PC. A game that waits on a thread of its own and begins before rendering
// (as DCS does) keeps Turbo.
//
// This runs on real threads and steady_clock, through the layer's own hooks;
// how many frames the window needs is TestUpstreamTurboDetectorWindow's job,
// on scripted times. Here a loaded machine (other builds) can make a pool
// thread wake late for whole stretches, so the Toolkit shape gets as many
// frames as it needs (up to kMaxFrames, several seconds) and must be seen and
// stood aside from on the frame after; the game shape runs a long session and
// must never be seen. Load only removes matches (a late wake, a preempted
// begin), never adds them: the game's 3 ms render between begin and end can
// never fit the 1 ms begin bound.
void TestUpstreamToolkitTurboStandsAside() {
    constexpr int kMaxFrames = 1200;
    constexpr int kGameFrames = 300;
    for (const bool toolkit : {true, false}) {
        FakeRuntime runtime;
        TurboHarness harness(runtime, depthxr::TurboPacingMode::kAsync);
        depthxr::TurboFrameTestPeer::SetToolkitAbove(true);
        auto end = FrameEndInfo();
        Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end) == XR_SUCCESS &&
                   depthxr::TurboFrameTestPeer::WaitForAsyncPrediction(),
               "Upstream Turbo establishment did not publish its runtime wait");
        Expect(depthxr::TurboFrameTestPeer::TurboEffective(), "Turbo must be engaged before the pattern is seen");

        // One long-lived pool thread, as the Toolkit's: woken as each end
        // returns, it waits the next frame (every 15th starts 5 ms late, as on
        // a busy PC, whatever the machine adds).
        std::mutex pool_mutex;
        std::condition_variable pool_cv;
        int requested = 0, done = 0;
        bool stop = false;
        XrFrameState pool_state{XR_TYPE_FRAME_STATE};
        std::thread pool([&] {
            std::unique_lock lock(pool_mutex);
            for (;;) {
                pool_cv.wait(lock, [&] { return stop || requested > done; });
                if (stop) return;
                const int frame = done + 1;
                lock.unlock();
                if (frame % 15 == 0) std::this_thread::sleep_for(5ms);
                XrFrameState state{XR_TYPE_FRAME_STATE};
                Expect(AppWait(&state) == XR_SUCCESS, "Upstream Turbo app wait failed");
                lock.lock();
                pool_state = state;
                ++done;
                pool_cv.notify_all();
            }
        });
        const auto pool_wait = [&] {
            std::unique_lock lock(pool_mutex);
            ++requested;
            pool_cv.notify_all();
            pool_cv.wait(lock, [&] { return done == requested; });
            return pool_state;
        };

        int seen_at = 0, frames = 0;
        bool stood_aside_next = false;
        const int limit = toolkit ? kMaxFrames : kGameFrames;
        for (int frame = 1; frame <= limit; ++frame) {
            const XrFrameState state = pool_wait();
            if (toolkit) {
                std::this_thread::sleep_for(3ms); // the game renders, then the layer above begins and ends
                Expect(XR_SUCCEEDED(AppBegin()), "Upstream Turbo app begin failed");
            } else {
                Expect(XR_SUCCEEDED(AppBegin()), "Upstream Turbo app begin failed");
                std::this_thread::sleep_for(3ms); // the game renders between its begin and end
            }
            end.displayTime = state.predictedDisplayTime;
            Expect(XR_SUCCEEDED(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end)),
                   "Upstream Turbo submit failed (frame " + std::to_string(frame) + ")");
            frames = frame;
            if (seen_at) {
                // The frame after the one that saw it: Turbo has stood aside.
                stood_aside_next = !depthxr::TurboFrameTestPeer::TurboEffective();
                break;
            }
            if (depthxr::TurboFrameTestPeer::UpstreamTurboSeen()) seen_at = frame;
        }
        {
            std::scoped_lock lock(pool_mutex);
            stop = true;
            pool_cv.notify_all();
        }
        pool.join();

        if (toolkit) {
            std::cout << "Upstream Turbo: Toolkit's pattern seen at frame " << seen_at << " (window "
                      << depthxr::UpstreamTurboDetector::kWindow << ")" << std::endl;
            Expect(seen_at > 0, "Toolkit's Turbo was not seen in " + std::to_string(frames) + " frames");
            // The establishment end above is the window's first frame.
            Expect(seen_at + 1 >= static_cast<int>(depthxr::UpstreamTurboDetector::kWindow),
                   "Toolkit's Turbo was seen at frame " + std::to_string(seen_at) +
                       ", before a window could hold enough frames");
            Expect(stood_aside_next && !depthxr::TurboFrameTestPeer::TurboEffective(),
                   "Turbo must stand aside for OpenXR Toolkit's Turbo above it (seen at frame " +
                       std::to_string(seen_at) + ")");
            Expect(!depthxr::TurboFrameTestPeer::Handoff().wait_valid,
                   "Standing aside must let the engaged async pipeline's worker wait go");
        } else {
            Expect(!seen_at && frames == kGameFrames && depthxr::TurboFrameTestPeer::TurboEffective(),
                   "Turbo must stay engaged for a game that begins before it renders (seen at frame " +
                       std::to_string(seen_at) + ")");
        }
        Expect(runtime.StaleRejections() == 0, "Standing aside must not submit a stale frame");
        depthxr::TurboFrameTestPeer::SetToolkitAbove(false);
    }
}

void TestRepeatedSubmissionFailuresSuspend() {
    FakeRuntime runtime;
    TurboHarness harness(runtime, depthxr::TurboPacingMode::kAsync);
    const auto end_info = FrameEndInfo();
    runtime.SetEndResult(XR_ERROR_TIME_INVALID);
    for (int i = 0; i < 3; ++i) {
        Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_ERROR_TIME_INVALID,
               "Submission errors must be returned to the app");
        Expect(depthxr::TurboFrameTestPeer::AutoSuspended() == (i == 2),
               "Submission breaker must trip at three consecutive errors");
    }
    Expect(!depthxr::TurboFrameTestPeer::Handoff().wait_valid && runtime.WaitCalls() == 0,
           "Failed submissions must not start an async worker wait");
}

void TestPredictionHistoryIsBoundedAndSessionLocal() {
    using History = depthxr::TurboPredictionHistory;
    History history;
    history.NativeWait(1000, 100);
    history.AppWait(1001, History::Origin::kSequencedCache, 17);
    auto prediction = history.Find(1001);
    Expect(prediction && prediction->app_wait == 1 && prediction->native_display_time == 1000 &&
               prediction->native_period == 100 && prediction->native_generation == 1 &&
               prediction->trace_id == 17,
           "Prediction history lost the app wait's native origin");
    history.NativeWait(1100, 100);
    history.AppWait(1001, History::Origin::kAsyncCache, 18);
    prediction = history.Find(1001);
    Expect(prediction && prediction->app_wait == 2 && prediction->native_generation == 2 &&
               prediction->origin == History::Origin::kAsyncCache,
           "Repeated times should identify their most recent app wait");
    for (std::size_t i = 0; i < History::kCapacity; ++i)
        history.AppWait(2000 + static_cast<XrTime>(i), History::Origin::kRuntime, 0);
    Expect(!history.Find(1001) && history.Find(2000) && !history.Find(9000),
           "Prediction history did not bound its storage or invented an unmatched origin");
    history.Reset();
    Expect(!history.Find(2000) && history.NativeGeneration() == 0,
           "A session reset retained a prior session's prediction");
}

void LocatePrediction(XrTime time) {
    XrViewLocateInfo info{XR_TYPE_VIEW_LOCATE_INFO};
    info.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    info.displayTime = time;
    std::array<XrView, 2> views{{{XR_TYPE_VIEW}, {XR_TYPE_VIEW}}};
    std::uint32_t count = 0;
    Expect(depthxr::TurboFrameTestPeer::LocateRuntimeViews(info, 2, &count, views.data(),
                                                         &FakeRuntime::LocateViews) == XR_SUCCESS && count == 2,
           "Prediction replay could not locate the app's views");
}

// Reproduce the observed T/T+1/T+2 overlap with a runtime wait barrier, then
// preserve exact wait -> locate -> submit identity across a scripted -30.
// The script rejects the overlapping frame: it exercises recovery. In the field
// that frame got the cache + 2 ns (T+2), older than SteamVR's previous frame
// prediction, so SteamVR rejected it. Since 0.20.1 each app wait gets the frame
// it ends in: the queued frame (one unended ahead of it) the cache plus a
// period, the overlapping one (one unended, the runtime wait in flight) two
// periods, and against the completed-before-poll control's fresh native timing
// one period.
void TestSequencedPredictionOverlapReplay(bool native_completed_before_poll) {
    constexpr XrTime t = 18'956'319'169'600;
    constexpr XrTime next = 18'956'327'499'300;
    constexpr XrTime last = 18'956'335'835'700;
    constexpr XrDuration first_period = 8'333'332;
    constexpr XrDuration next_period = 8'333'400;
    FakeRuntime runtime;
    // Native timing from the forced-sequenced first-fault window, including
    // jitter. These are data, not a manufactured acceptance threshold.
    runtime.PredictionSequence({{t, first_period}, {next, next_period}, {last, next_period}});
    TurboHarness harness(runtime, depthxr::TurboPacingMode::kSequenced);
    auto end = FrameEndInfo();
    Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end) == XR_SUCCESS,
           "Prediction replay failed to enter the sequenced handshake");
    XrFrameState initial{XR_TYPE_FRAME_STATE};
    Expect(AppWait(&initial) == XR_SUCCESS && initial.predictedDisplayTime == t && AppBegin() == XR_SUCCESS,
           "Prediction replay's handshake did not expose its native time");
    LocatePrediction(initial.predictedDisplayTime);
    XrFrameState ahead{XR_TYPE_FRAME_STATE};
    const XrTime queued = t + first_period;
    Expect(AppWait(&ahead) == XR_SUCCESS && ahead.predictedDisplayTime == queued && AppBegin() == XR_SUCCESS,
           "Prediction replay did not expose the queued app prediction");
    LocatePrediction(ahead.predictedDisplayTime);

    runtime.BlockWait();
    end.displayTime = initial.predictedDisplayTime;
    auto submitting = std::async(std::launch::async, [&] {
        return depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end);
    });
    Expect(runtime.WaitForWaitEntered(2), "Prediction replay did not enter the post-submit native wait");
    if (native_completed_before_poll) {
        runtime.ReleaseWait();
        Expect(submitting.wait_for(2s) == std::future_status::ready && submitting.get() == XR_SUCCESS,
               "Completed-before-poll control did not publish native timing");
    }
    auto poll = std::async(std::launch::async, [] {
        XrFrameState state{XR_TYPE_FRAME_STATE};
        Expect(AppWait(&state) == XR_SUCCESS, "Prediction replay's overlapping app wait failed");
        return state;
    });
    Expect(poll.wait_for(2s) == std::future_status::ready,
           "The sequenced interception shield blocked behind the native wait");
    const XrFrameState overlapping = poll.get();
    const XrTime expected = native_completed_before_poll ? next + next_period : t + 2 * first_period;
    Expect(overlapping.predictedDisplayTime == expected &&
               overlapping.predictedDisplayPeriod == (native_completed_before_poll ? next_period : first_period) &&
               overlapping.shouldRender == XR_TRUE,
           "Prediction replay lost the controlled native/cache interleaving");
    const auto provenance = depthxr::TurboFrameTestPeer::Prediction(expected);
    Expect(provenance && provenance->native_display_time == (native_completed_before_poll ? next : t) &&
               provenance->native_generation == (native_completed_before_poll ? 2 : 1) &&
               provenance->origin == depthxr::TurboPredictionHistory::Origin::kSequencedCache,
           "An overlapping app wait was correlated with a later native publication");
    Expect(runtime.WaitCalls() == 2 && runtime.MaxConcurrentWaits() == 1,
           "An overlapping app wait escaped the persistent shield");
    LocatePrediction(overlapping.predictedDisplayTime);
    if (!native_completed_before_poll) {
        Expect(submitting.wait_for(0ms) == std::future_status::timeout,
               "Native wait barrier did not hold the post-submit wait");
        runtime.ReleaseWait();
        Expect(submitting.wait_for(2s) == std::future_status::ready && submitting.get() == XR_SUCCESS,
               "Prediction replay did not resume after releasing the native wait");
    }

    Expect(AppBegin() == XR_SUCCESS, "Queued replay frame did not begin");
    end.displayTime = ahead.predictedDisplayTime;
    Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end) == XR_SUCCESS,
           "The accepted queued-frame control was rejected");
    Expect(AppBegin() == XR_SUCCESS, "Overlapping replay frame did not begin");
    runtime.SetEndResult(XR_ERROR_TIME_INVALID, true, 1);
    end.displayTime = overlapping.predictedDisplayTime;
    const auto log_start = depthxr::TurboFrameTestPeer::Log().size();
    Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end) == XR_ERROR_TIME_INVALID,
           "A scripted runtime rejection was not returned to the application");
    const auto log = depthxr::TurboFrameTestPeer::Log().substr(log_start);
    Expect(log.find("Turbo rejected display time: submitted=" + std::to_string(expected)) != std::string::npos &&
               log.find("origin=sequenced-cache") != std::string::npos &&
               log.find("nativeAtWait=" + std::to_string(native_completed_before_poll ? next : t)) !=
                   std::string::npos,
           "The first timestamp failure did not retain its original prediction provenance");
    const std::vector<XrTime> located{t, queued, expected};
    const std::vector<XrTime> submitted{20'000'000'000, t, queued, expected};
    Expect(runtime.LocatedPredictions() == located && runtime.SubmittedPredictions() == submitted,
           "The runtime received a substitute timestamp unrelated to the located app views, or a retry");
    Expect(runtime.NativePredictions() == std::vector<XrTime>{t, next, last} &&
               runtime.BeginRejections() == 0 && runtime.EndRejections() == 0 && runtime.StackedWaits() == 0,
           "The replay's runtime wait/begin/end ownership became invalid before the timestamp rejection");
}

// A separate negative control from the no-clamp async failure class: a whole
// 100ns native prediction can still receive -30. No test acceptance model
// rejects timestamps by quantum or by an inferred latest-wait age threshold.
void TestAsyncTimestampFailureWithoutMonotonicCorrection() {
    constexpr XrTime t = 19'278'307'671'400;
    FakeRuntime runtime;
    runtime.PredictionSequence(t, 8'333'400);
    TurboHarness harness(runtime, depthxr::TurboPacingMode::kAsync);
    auto end = FrameEndInfo();
    Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end) == XR_SUCCESS &&
               depthxr::TurboFrameTestPeer::WaitForAsyncPrediction(),
           "Async timestamp control did not publish its native wait");
    XrFrameState state{XR_TYPE_FRAME_STATE};
    Expect(AppWait(&state) == XR_SUCCESS && state.predictedDisplayTime == t && AppBegin() == XR_SUCCESS,
           "Async no-clamp control changed the native timestamp");
    LocatePrediction(t);
    const auto origin = depthxr::TurboFrameTestPeer::Prediction(t);
    Expect(origin && origin->origin == depthxr::TurboPredictionHistory::Origin::kAsyncCache &&
               origin->native_display_time == t,
           "Async no-clamp control was misidentified as extrapolation");
    runtime.SetEndResult(XR_ERROR_TIME_INVALID, true, 1);
    end.displayTime = t;
    Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end) == XR_ERROR_TIME_INVALID,
           "Async whole-100ns rejection was hidden or retried");
    Expect(runtime.LocatedPredictions() == std::vector<XrTime>{t} &&
               runtime.SubmittedPredictions() == std::vector<XrTime>{20'000'000'000, t} &&
               runtime.StackedWaits() == 0 && runtime.BeginRejections() == 0 && runtime.EndRejections() == 0,
           "Async timestamp failure changed pose timing or native call ownership");
}

XrResult AppFrame(const XrFrameEndInfo& end_info) {
    XrFrameState state{XR_TYPE_FRAME_STATE};
    const XrResult wait_result = AppWait(&state);
    if (XR_FAILED(wait_result)) return wait_result;
    const XrResult begin_result = AppBegin();
    if (XR_FAILED(begin_result)) return begin_result;
    return depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info);
}

void ExpectHealthyFrames(FakeRuntime& runtime, int count, const std::string& context) {
    const auto end_info = FrameEndInfo();
    for (int frame = 0; frame < count; ++frame) {
        Expect(AppFrame(end_info) == XR_SUCCESS, context + ": an application frame failed after recovery");
    }
    Expect(runtime.StackedWaits() == 0 && runtime.MaxConcurrentWaits() == 1,
           context + ": a runtime wait was stacked on an unbegun frame or duplicated");
}

double ElapsedMs(std::chrono::steady_clock::time_point start) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
}

std::string ReadDirectory(const std::filesystem::path& directory) {
    std::string text;
    std::error_code error;
    for (const auto& entry : std::filesystem::directory_iterator(directory, error)) {
        std::ifstream stream(entry.path());
        text.append(std::istreambuf_iterator<char>(stream), {});
    }
    return text;
}

// A conformant runtime rejects a begin before its wait completes and finishes
// the wait itself: Turbo waits for it and submits the frame (previously this
// suspended Turbo and failed the application's xrEndFrame).
void TestConformantLateWaitIsWaitedFor() {
    FakeRuntime runtime;
    TurboHarness harness(runtime, depthxr::TurboPacingMode::kAsync);
    const auto end_info = FrameEndInfo();
    Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_SUCCESS &&
               runtime.WaitForWaitExited(1), "Late-wait test could not establish async pacing");
    XrFrameState state{XR_TYPE_FRAME_STATE};
    for (int late = 0; late < 2; ++late) {
        // Block only the next worker wait, never one still being issued.
        Expect(runtime.WaitForWaitExited(1 + 2 * late), "Previous worker wait did not complete");
        Expect(AppWait(&state) == XR_SUCCESS && XR_SUCCEEDED(AppBegin()), "Late-wait virtual frame failed");
        runtime.BlockWait();
        Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_SUCCESS,
               "Frame before the late wait failed");
        Expect(AppWait(&state) == XR_SUCCESS && XR_SUCCEEDED(AppBegin()), "Late-wait app frame was not fabricated");
        const int ends_before = runtime.EndCalls();
        auto release = std::async(std::launch::async, [&runtime] {
            std::this_thread::sleep_for(600ms);
            runtime.ReleaseWait();
        });
        const auto start = std::chrono::steady_clock::now();
        Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_SUCCESS,
               "A late conformant wait failed the application's xrEndFrame");
        const double elapsed = ElapsedMs(start);
        release.get();
        Expect(elapsed >= 550.0 && elapsed < 2200.0, "Late wait was not waited for within its bound");
        Expect(runtime.EndCalls() == ends_before + 1, "Late-wait frame was not submitted exactly once");
    }
    Expect(runtime.BeginRejections() == 1 && depthxr::TurboFrameTestPeer::WaitsBeforeBegin(),
           "A conformant runtime was probed with more than one early xrBeginFrame");
    Expect(!depthxr::TurboFrameTestPeer::AutoSuspended() &&
               depthxr::TurboFrameTestPeer::PacingMode() == depthxr::TurboPacingMode::kAsync,
           "Two isolated late waits suspended or abandoned async pacing");
    ExpectHealthyFrames(runtime, 32, "Late conformant wait");
}

// A runtime wait that never completes must not freeze the application inside
// VectorXR: the frame is dropped after a bounded wait, the next app poll still
// waits briefly for the runtime, and forwarding resumes as soon as the runtime
// completes the wait.
void TestStuckWaitDropsFrameThenResumes() {
    FakeRuntime runtime;
    TurboHarness harness(runtime, depthxr::TurboPacingMode::kAsync);
    const auto end_info = FrameEndInfo();
    Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_SUCCESS &&
               runtime.WaitForWaitExited(1), "Stuck-wait test could not establish async pacing");
    XrFrameState state{XR_TYPE_FRAME_STATE};
    Expect(AppWait(&state) == XR_SUCCESS && XR_SUCCEEDED(AppBegin()), "Stuck-wait first frame failed");
    runtime.BlockWait();
    Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_SUCCESS,
           "Stuck-wait frame before the stall failed");
    Expect(AppWait(&state) == XR_SUCCESS && XR_SUCCEEDED(AppBegin()), "Stuck-wait app frame was not fabricated");
    const int ends_before = runtime.EndCalls();
    const auto start = std::chrono::steady_clock::now();
    Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_SUCCESS,
           "A stuck runtime wait returned an error to the application");
    const double elapsed = ElapsedMs(start);
    Expect(elapsed >= 2000.0 && elapsed < 3000.0, "Stuck-wait xrEndFrame was not bounded");
    Expect(runtime.EndCalls() == ends_before && depthxr::TurboFrameTestPeer::Handoff().wait_valid,
           "A frame was submitted without its wait, or the retained wait was discarded");
    XrFrameState next{XR_TYPE_FRAME_STATE};
    auto poll = std::async(std::launch::async, [&next] { return AppWait(&next); });
    Expect(poll.wait_for(50ms) == std::future_status::timeout,
           "The next app poll did not wait for the runtime's outstanding wait at all");
    runtime.ReleaseWait();
    Expect(poll.wait_for(2s) == std::future_status::ready && poll.get() == XR_SUCCESS,
           "The app poll did not resume when the runtime completed its wait");
    Expect(next.shouldRender == XR_TRUE, "A poll that got its runtime wait asked the app not to render");
    Expect(XR_SUCCEEDED(AppBegin()) &&
               depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_SUCCESS &&
               runtime.EndCalls() == ends_before + 1,
           "Forwarding did not resume after the stuck wait completed");
    ExpectHealthyFrames(runtime, 16, "Stuck wait");
}

// Issue #88 (DCS on Windows Mixed Reality): the game froze after shouldRender
// turned FALSE and never reached xrEndSession, as it does when the runtime
// holds Turbo's pipelined wait: the game's next xrWaitFrame waited on it with
// no bound. While the runtime holds the wait, every app frame call is now
// bounded: polls report shouldRender FALSE, frames are dropped, and each held
// frame counts as a stall whatever the app's cadence, so Auto falls back and
// then suspends. Forwarding resumes in order once the runtime completes it.
void TestHeldWaitKeepsFrameLoopRunning() {
    FakeRuntime runtime;
    TurboHarness harness(runtime, depthxr::TurboPacingMode::kAsync);
    depthxr::TurboFrameTestPeer::SetPolicy(depthxr::TurboPacingMode::kAsync,
                                          depthxr::TurboFrameTestPeer::Source::kProbing);
    const auto end_info = FrameEndInfo();
    Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_SUCCESS &&
               runtime.WaitForWaitExited(1), "Held-wait test could not establish async pacing");
    XrFrameState state{XR_TYPE_FRAME_STATE};
    Expect(AppWait(&state) == XR_SUCCESS && XR_SUCCEEDED(AppBegin()), "Held-wait first frame failed");
    runtime.BlockWait();
    Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_SUCCESS &&
               runtime.WaitForWaitEntered(2), "Held-wait frame before the hold failed");
    const int ends_before = runtime.EndCalls();

    // DCS polls its next frame before it submits this one. The first poll is
    // fabricated; the second used to wait for the runtime indefinitely.
    Expect(AppWait(&state) == XR_SUCCESS && state.shouldRender == XR_TRUE && XR_SUCCEEDED(AppBegin()),
           "Held-wait app frame was not fabricated");
    auto start = std::chrono::steady_clock::now();
    Expect(AppWait(&state) == XR_SUCCESS, "A held runtime wait failed the application's xrWaitFrame");
    double elapsed = ElapsedMs(start);
    Expect(elapsed >= 1900.0 && elapsed < 2600.0,
           "A poll on a held runtime wait took " + std::to_string(elapsed) + "ms instead of its bound");
    Expect(state.shouldRender == XR_FALSE, "A frame the runtime never granted did not report shouldRender FALSE");

    // The held wait is not waited for again: each frame (submit, begin, the
    // overlapping next poll) costs about two drain bounds. Probing Auto falls
    // back to sequenced pacing after two held frames, and sequenced pacing
    // suspends Turbo after three more.
    int frames = 0;
    while (!depthxr::TurboFrameTestPeer::AutoSuspended() && frames < 8) {
        start = std::chrono::steady_clock::now();
        Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_SUCCESS,
               "A held runtime wait failed the application's xrEndFrame");
        Expect(XR_SUCCEEDED(AppBegin()) && AppWait(&state) == XR_SUCCESS && state.shouldRender == XR_FALSE,
               "A frame on a held runtime wait was not fabricated with shouldRender FALSE");
        elapsed = ElapsedMs(start);
        Expect(elapsed < 1000.0, "A frame on a held runtime wait took " + std::to_string(elapsed) + "ms");
        ++frames;
    }
    Expect(depthxr::TurboFrameTestPeer::AutoSuspended() && frames == 5 &&
               depthxr::TurboFrameTestPeer::PacingMode() == depthxr::TurboPacingMode::kSequenced,
           "Held frames did not fall back to sequenced pacing and then suspend Turbo (frames=" +
               std::to_string(frames) + ")");
    Expect(runtime.EndCalls() == ends_before && runtime.BeginRejections() == 1 && runtime.StackedWaits() == 0 &&
               runtime.MaxConcurrentWaits() == 1 && depthxr::TurboFrameTestPeer::Handoff().wait_valid,
           "A frame was submitted without its runtime wait, a wait was stacked, or the held wait was discarded");

    // Suspended Turbo keeps the held frame's ownership; the completed wait
    // hands pacing to the frame thread, re-coupled to runtime pacing.
    runtime.ReleaseWait();
    Expect(runtime.WaitForWaitExited(2), "The held wait never returned after release");
    Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_SUCCESS &&
               runtime.EndCalls() == ends_before + 1,
           "Forwarding did not resume once the runtime completed the held wait");
    Expect(depthxr::TurboFrameTestPeer::SequencedState() == depthxr::TurboFrameTestPeer::ActiveState() &&
               !depthxr::TurboFrameTestPeer::Handoff().wait_valid,
           "The completed held wait did not hand pacing to the frame thread");
    Expect(XR_SUCCEEDED(AppBegin()) &&
               depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_SUCCESS &&
               runtime.EndCalls() == ends_before + 2,
           "The frame polled during the hold was not submitted after it");
    ExpectHealthyFrames(runtime, 16, "Held wait");
    Expect(runtime.EndRejections() == 0 && runtime.BeginRejections() == 1 && runtime.ValidStructs(),
           "Recovery from a held wait violated runtime frame order");
}

// Issue #88's exit: with the runtime still holding the wait, the game's frame
// loop keeps running, reaches xrEndSession, and the session ends without it.
void TestHeldWaitStillReachesSessionEnd() {
    FakeRuntime runtime;
    TurboHarness harness(runtime, depthxr::TurboPacingMode::kAsync);
    const auto end_info = FrameEndInfo();
    Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_SUCCESS &&
               runtime.WaitForWaitExited(1), "Held-exit test could not establish async pacing");
    runtime.BlockWait();
    Expect(AppFrame(end_info) == XR_SUCCESS && runtime.WaitForWaitEntered(2),
           "Held-exit frame before the hold failed");
    // One late-wait bound, then each frame costs only the drain bounds.
    const auto start = std::chrono::steady_clock::now();
    for (int frame = 0; frame < 3; ++frame) {
        Expect(AppFrame(end_info) == XR_SUCCESS, "A frame on a held runtime wait failed");
    }
    const double loop_ms = ElapsedMs(start);
    Expect(loop_ms < 4500.0, "Three frames on a held runtime wait took " + std::to_string(loop_ms) + "ms");
    const auto worker = depthxr::TurboFrameTestPeer::WorkerCompletion();
    const auto end_start = std::chrono::steady_clock::now();
    Expect(depthxr::TurboFrameTestPeer::EndFaultedSession() == XR_SUCCESS,
           "xrEndSession failed while the runtime held Turbo's wait");
    const double end_ms = ElapsedMs(end_start);
    Expect(end_ms < 6000.0, "xrEndSession waited " + std::to_string(end_ms) + "ms on the held wait");
    Expect(!depthxr::TurboFrameTestPeer::WorkerJoinable(),
           "xrEndSession left a stuck async worker attached across session end");
    Expect(runtime.StackedWaits() == 0 && runtime.EndRejections() == 0 && runtime.MaxConcurrentWaits() == 1,
           "Ending the session around a held wait violated runtime frame order");
    runtime.ReleaseWait();
    Expect(worker.valid() && worker.wait_for(2s) == std::future_status::ready,
           "The held wait never finished publishing its result after release");
    Expect(!depthxr::TurboFrameTestPeer::StaleCompletionPublished(),
           "A held wait from an ended session published into the next session's state");
}

// PiOpenXR/Oculus/Varjo: the off-thread wait completes only after a submit.
// Auto discovery must keep accepting those early begins and fall back to
// frame-thread pacing (restores the coverage the strict-only fixture lost).
void TestInterlockedRuntimeAutoFallsBackToSequenced() {
    FakeRuntime runtime;
    runtime.InterlockOffThreadWaits();
    TurboHarness harness(runtime, depthxr::TurboPacingMode::kAsync);
    depthxr::TurboFrameTestPeer::SetPolicy(depthxr::TurboPacingMode::kAsync,
                                          depthxr::TurboFrameTestPeer::Source::kProbing);
    const auto end_info = FrameEndInfo();
    Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_SUCCESS &&
               runtime.WaitForWaitEntered(1), "Interlock test could not establish async pacing");
    int frames = 0;
    while (depthxr::TurboFrameTestPeer::SequencedState() != depthxr::TurboFrameTestPeer::ActiveState() &&
           frames < 8) {
        Expect(AppFrame(end_info) == XR_SUCCESS, "An interlocked async frame failed");
        ++frames;
    }
    Expect(depthxr::TurboFrameTestPeer::PacingMode() == depthxr::TurboPacingMode::kSequenced &&
               depthxr::TurboFrameTestPeer::SequencedState() == depthxr::TurboFrameTestPeer::ActiveState() &&
               frames <= 5,
           "Auto did not hand interlocked async pacing to the frame thread after two stalls");
    Expect(!depthxr::TurboFrameTestPeer::AutoSuspended() && runtime.BeginRejections() == 0,
           "The interlock fallback suspended Turbo or was rejected");
    const auto start = std::chrono::steady_clock::now();
    ExpectHealthyFrames(runtime, 64, "Interlocked fallback");
    Expect(ElapsedMs(start) < 64 * 50.0, "Frame-thread pacing still stalled on the interlocked runtime");
}

// A forced async strategy is never adapted, but stalls must still end in a
// suspension that keeps frames flowing rather than freezing the game.
void TestInterlockedForcedAsyncSuspendsAndKeepsRunning() {
    FakeRuntime runtime;
    runtime.InterlockOffThreadWaits();
    TurboHarness harness(runtime, depthxr::TurboPacingMode::kAsync);
    const auto end_info = FrameEndInfo();
    Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_SUCCESS,
           "Forced interlock test could not establish async pacing");
    int frames = 0;
    while (!depthxr::TurboFrameTestPeer::AutoSuspended() && frames < 16) {
        Expect(AppFrame(end_info) == XR_SUCCESS, "A forced interlocked async frame failed");
        ++frames;
    }
    Expect(depthxr::TurboFrameTestPeer::AutoSuspended(), "Repeated forced-async stalls never suspended Turbo");
    ExpectHealthyFrames(runtime, 32, "Forced interlocked suspension");
    Expect(depthxr::TurboFrameTestPeer::PacingMode() == depthxr::TurboPacingMode::kSequenced,
           "A suspended interlocked pipeline was not handed to the frame thread");
}

// Ressay's -37: the runtime rejected the deferred begin after a completed
// wait. The runtime proved it holds no waited frame, so the frame is opened on
// the frame thread and the game keeps running; the event is recorded as a
// recovered (non-blocking) fault and freezes recorder history.
void TestOwnershipDesyncRecoversInSession() {
    FakeRuntime runtime;
    TurboHarness harness(runtime, depthxr::TurboPacingMode::kAsync);
    const auto recovery_path = std::filesystem::temp_directory_path() /
        ("vxr-desync-" + std::to_string(GetCurrentProcessId()));
    std::filesystem::remove_all(recovery_path);
    depthxr::TurboFrameTestPeer::ConfigureRecovery(recovery_path);
    const auto recorder_log = depthxr::TurboFrameTestPeer::StartRecorder(recovery_path / "frame.log");
    const auto end_info = FrameEndInfo();
    Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_SUCCESS &&
               runtime.WaitForWaitExited(1), "Desync test could not establish a completed wait");
    XrFrameState state{XR_TYPE_FRAME_STATE};
    Expect(AppWait(&state) == XR_SUCCESS && XR_SUCCEEDED(AppBegin()), "Desync virtual frame failed");
    runtime.DropWaitTokens();
    Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_SUCCESS,
           "A rejected deferred begin was returned to the application instead of recovered");
    Expect(runtime.BeginRejections() == 1 &&
               depthxr::TurboFrameTestPeer::PacingMode() == depthxr::TurboPacingMode::kSequenced &&
               depthxr::TurboFrameTestPeer::SequencedState() == depthxr::TurboFrameTestPeer::ActiveState(),
           "Desync recovery did not continue on frame-thread pacing");
    ExpectHealthyFrames(runtime, 32, "Ownership desync");
    Expect(!depthxr::TurboFrameTestPeer::AutoSuspended() && depthxr::TurboFrameTestPeer::FailureReason().empty(),
           "A single recovered desync suspended or blocked Turbo");
    const std::string faults = ReadDirectory(recovery_path / "faults");
    Expect(faults.find("recovered") != std::string::npos && faults.find("xrBeginFrame") != std::string::npos,
           "The recovered fault was not archived with its operation");
    depthxr::TurboFrameTestPeer::EndRecorder();
    std::string recording;
    for (unsigned part = 0; part < 2; ++part) {
        std::ifstream stream(depthxr::TurboTimingTrace::RecorderPath(recorder_log, part));
        recording.append(std::istreambuf_iterator<char>(stream), {});
    }
    Expect(recording.find("fault.begin") != std::string::npos && recording.find("a=-37") != std::string::npos &&
               recording.find("recover.handover") != std::string::npos,
           "Flight recorder omitted the fault or its recovery");
    Expect(std::filesystem::exists(depthxr::TurboFrameTestPeer::SnapshotPath(recorder_log)),
           "A fault did not freeze a recorder snapshot");
    depthxr::TurboFrameTestPeer::ReleaseLog(recovery_path / "released.log");
    std::error_code error;
    std::filesystem::remove_all(recovery_path, error);
}

// Watched calls' enter and exit records stay in the flight recorder files.
// The ordinary log's sampled bursts, the only timing history that outlives
// the recorder's rotation, must still time each runtime wait, begin and
// submission with records of their own.
void TestSampledBurstsKeepRuntimeCalls() {
    FakeRuntime runtime;
    TurboHarness harness(runtime, depthxr::TurboPacingMode::kSequenced);
    const auto directory = std::filesystem::temp_directory_path() /
        ("vxr-burst-" + std::to_string(GetCurrentProcessId()));
    std::filesystem::remove_all(directory);
    depthxr::TurboFrameTestPeer::StartRecorder(directory / "frame.log");
    const auto end_info = FrameEndInfo();
    Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_SUCCESS,
           "Sampled burst test could not establish pacing");
    for (int frame = 0; frame < 4; ++frame) {
        depthxr::TurboFrameTestPeer::SampleNextSecond();
        Expect(AppFrame(end_info) == XR_SUCCESS, "Sampled burst test frame failed");
    }
    depthxr::TurboFrameTestPeer::EndRecorder();
    const std::string log = depthxr::TurboFrameTestPeer::Log();
    for (const char* event : {"begin.enter", "runtime.wait.enter", "runtime.wait.return", "runtime.begin.enter",
                              "runtime.begin.return", "submit.enter", "submit.return"}) {
        Expect(log.find(std::string(" event=") + event + " ") != std::string::npos,
               std::string("The ordinary log's sampled burst has no ") + event + " record");
    }
    std::error_code error;
    std::filesystem::remove_all(directory, error);
}

// HandOverTurboToFrameThread switches shields, wakes waiters, then takes
// the config lock to update the pacing setting. A waiter in that window
// already needs the frame thread's prediction for its queued frame.
void TestPredictionDuringFrameThreadHandover() {
    FakeRuntime runtime;
    TurboHarness harness(runtime, depthxr::TurboPacingMode::kAsync);
    depthxr::TurboFrameTestPeer::NeedSequencedCompensation();
    XrFrameState first{XR_TYPE_FRAME_STATE};
    XrFrameState queued{XR_TYPE_FRAME_STATE};
    Expect(AppWait(&first) == XR_SUCCESS && XR_SUCCEEDED(AppBegin()) && AppWait(&queued) == XR_SUCCESS,
           "The frame thread's shield should keep handing out app frames during a handover");
    const auto prediction = depthxr::TurboFrameTestPeer::Prediction(queued.predictedDisplayTime);
    Expect(prediction && prediction->origin == depthxr::TurboPredictionHistory::Origin::kSequencedCache &&
               queued.predictedDisplayTime == 10'000'000'000 + queued.predictedDisplayPeriod && runtime.WaitCalls() == 0,
           "The queued frame should get the next frame thread prediction as soon as its shield takes ownership");
}

// An app poll already blocked on the async handoff when a failure hands frame
// ownership to the frame thread must stay fabricated. Falling through to a
// real runtime wait would race the frame thread's own wait.
void TestHandoverKeepsBlockedPollShielded() {
    FakeRuntime runtime;
    TurboHarness harness(runtime, depthxr::TurboPacingMode::kAsync);
    const auto end_info = FrameEndInfo();
    Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_SUCCESS &&
               runtime.WaitForWaitExited(1), "Blocked-poll test could not establish a completed wait");
    XrFrameState state{XR_TYPE_FRAME_STATE};
    Expect(AppWait(&state) == XR_SUCCESS && XR_SUCCEEDED(AppBegin()), "Blocked-poll virtual frame failed");
    runtime.DropWaitTokens();
    runtime.BlockBegin();
    auto end = std::async(std::launch::async, [&] {
        return depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info);
    });
    Expect(runtime.WaitForBeginEntered(1), "Deferred begin never reached the runtime");
    Expect(AppWait(&state) == XR_SUCCESS && XR_SUCCEEDED(AppBegin()), "First poll during the handoff failed");
    auto blocked_poll = std::async(std::launch::async, [] {
        XrFrameState next{XR_TYPE_FRAME_STATE};
        return AppWait(&next);
    });
    Expect(WaitForSecondPollBlock(), "Second poll did not wait on the handoff");
    runtime.ReleaseBegin();
    Expect(end.wait_for(3s) == std::future_status::ready && end.get() == XR_SUCCESS,
           "The handed-over frame was not recovered");
    Expect(blocked_poll.wait_for(2s) == std::future_status::ready && blocked_poll.get() == XR_SUCCESS,
           "The blocked poll did not resume after the handover");
    const std::vector<RuntimeCall> expected{
        RuntimeCall::kEnd, RuntimeCall::kWait,                       // async establishment + worker wait
        RuntimeCall::kBegin,                                         // deferred begin, rejected (-37)
        RuntimeCall::kWait, RuntimeCall::kBegin, RuntimeCall::kEnd,  // frame-thread recovery + submit
        RuntimeCall::kWait, RuntimeCall::kBegin,                     // sequenced post-submit pacing
    };
    Expect(runtime.Calls() == expected && runtime.StackedWaits() == 0,
           "A blocked poll reached the runtime alongside the frame thread's own wait");
    ExpectHealthyFrames(runtime, 16, "Handover with a blocked poll");
}

// A begin rejected for another reason may or may not have consumed the waited
// frame. Recovery probes with xrBeginFrame before any further wait, so it never
// stacks a wait on an unbegun frame (which the spec makes block forever).
void TestFailedBeginProbesBeforeWaiting(bool consumes_frame) {
    FakeRuntime runtime;
    TurboHarness harness(runtime, depthxr::TurboPacingMode::kAsync);
    const auto end_info = FrameEndInfo();
    Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_SUCCESS &&
               runtime.WaitForWaitExited(1), "Probe test could not establish a completed wait");
    XrFrameState state{XR_TYPE_FRAME_STATE};
    Expect(AppWait(&state) == XR_SUCCESS && XR_SUCCEEDED(AppBegin()), "Probe test virtual frame failed");
    runtime.SetBeginResult(XR_ERROR_RUNTIME_FAILURE, consumes_frame, 1);
    const auto calls_before = runtime.Calls().size();
    Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_SUCCESS,
           "A failed deferred begin was not recovered within the frame");
    const auto calls = runtime.Calls();
    Expect(calls.size() > calls_before + 1 && calls[calls_before] == RuntimeCall::kBegin &&
               calls[calls_before + 1] == RuntimeCall::kBegin,
           "Recovery did not probe with xrBeginFrame before waiting again");
    Expect(!depthxr::TurboFrameTestPeer::ProbeRequired(), "A settled probe stayed armed");
    ExpectHealthyFrames(runtime, 16, consumes_frame ? "Consumed failed begin" : "Unconsumed failed begin");
}

void TestAsyncWaitFailureRecoversOnFrameThread() {
    FakeRuntime runtime;
    runtime.SetWaitResult(XR_ERROR_RUNTIME_FAILURE, 1);
    TurboHarness harness(runtime, depthxr::TurboPacingMode::kAsync);
    const auto end_info = FrameEndInfo();
    Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_SUCCESS &&
               runtime.WaitForWaitExited(1), "Wait failure test could not establish async pacing");
    Expect(AppFrame(end_info) == XR_SUCCESS,
           "A failed async wait was returned to the application instead of recovered");
    Expect(runtime.EndCalls() == 2 && runtime.EndRejections() == 0,
           "The recovered frame was not submitted with a begun runtime frame");
    Expect(depthxr::TurboFrameTestPeer::PacingMode() == depthxr::TurboPacingMode::kSequenced,
           "A failed async wait did not hand pacing to the frame thread");
    ExpectHealthyFrames(runtime, 16, "Async wait failure");
}

void TestCompensationWaitFailureRetriesNextFrame() {
    FakeRuntime runtime;
    runtime.NoOpenFrame();
    runtime.SetWaitResult(XR_ERROR_RUNTIME_FAILURE, 1);
    TurboHarness harness(runtime, depthxr::TurboPacingMode::kSequenced);
    depthxr::TurboFrameTestPeer::NeedSequencedCompensation();
    const auto end_info = FrameEndInfo();
    Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_ERROR_RUNTIME_FAILURE,
           "Failed compensation wait was not returned");
    Expect(runtime.BeginCalls() == 0 && runtime.EndCalls() == 0 && !depthxr::TurboFrameTestPeer::AutoSuspended(),
           "Failed compensation wait fell through to submit or suspended on one failure");
    Expect(AppFrame(end_info) == XR_SUCCESS && runtime.EndCalls() == 1,
           "The next frame did not re-open and submit after a failed compensation wait");
    ExpectHealthyFrames(runtime, 16, "Compensation wait failure");
}

void TestSequencedPostSubmitFailureRecovers(bool fail_begin) {
    FakeRuntime runtime;
    TurboHarness harness(runtime, depthxr::TurboPacingMode::kSequenced);
    const auto end_info = FrameEndInfo();
    Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_SUCCESS,
           "Post-submit failure test could not start the sequenced handshake");
    XrFrameState state{XR_TYPE_FRAME_STATE};
    Expect(AppWait(&state) == XR_SUCCESS && XR_SUCCEEDED(AppBegin()), "Sequenced handshake failed");
    if (fail_begin) runtime.SetBeginResult(XR_ERROR_RUNTIME_FAILURE, false, 1);
    else runtime.SetWaitResult(XR_ERROR_RUNTIME_FAILURE, 1);
    Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_SUCCESS,
           "Failure preparing the next frame changed the already-accepted submit result");
    Expect(depthxr::TurboFrameTestPeer::ProbeRequired() == fail_begin,
           "A failed post-submit begin did not require a begin probe");
    const int waits_before = runtime.WaitCalls();
    Expect(AppFrame(end_info) == XR_SUCCESS, "The frame after a post-submit failure was not recovered");
    Expect(!fail_begin || runtime.WaitCalls() == waits_before + 1,
           "Recovery waited again instead of beginning the already-waited frame");
    ExpectHealthyFrames(runtime, 16, fail_begin ? "Post-submit begin failure" : "Post-submit wait failure");
    Expect(!depthxr::TurboFrameTestPeer::AutoSuspended(), "One post-submit failure suspended Turbo");
}

void TestSessionEndingWaitDoesNotCreateSafetyFault(XrResult error) {
    FakeRuntime runtime;
    runtime.NoOpenFrame();
    runtime.SetWaitResult(error);
    TurboHarness harness(runtime, depthxr::TurboPacingMode::kSequenced);
    depthxr::TurboFrameTestPeer::NeedSequencedCompensation();
    const auto end_info = FrameEndInfo();
    Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == error &&
               !depthxr::TurboFrameTestPeer::AutoSuspended() &&
               depthxr::TurboFrameTestPeer::FailureReason().empty() && runtime.EndCalls() == 0,
           "Ordinary session-ending wait created a Turbo fault or fell through to submit");
}

void TestRejectedEndRecovers(bool consumes_frame) {
    FakeRuntime runtime;
    TurboHarness harness(runtime, depthxr::TurboPacingMode::kAsync);
    runtime.SetEndResult(XR_ERROR_CALL_ORDER_INVALID, consumes_frame, 1);
    const auto end_info = FrameEndInfo();
    Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_ERROR_CALL_ORDER_INVALID,
           "A rejected submit result was not returned to the application");
    Expect(!depthxr::TurboFrameTestPeer::AutoSuspended(), "One rejected submit suspended Turbo");
    ExpectHealthyFrames(runtime, 16, consumes_frame ? "Consumed rejected end" : "Unconsumed rejected end");
}

// Persistent failures end Turbo's pacing, but every frame call still returns
// promptly, and forwarding resumes when the runtime recovers.
void TestPersistentFailuresSuspendWithoutStoppingFrames() {
    FakeRuntime runtime;
    TurboHarness harness(runtime, depthxr::TurboPacingMode::kSequenced);
    const auto end_info = FrameEndInfo();
    Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_SUCCESS,
           "Persistent-failure test could not start the sequenced handshake");
    XrFrameState state{XR_TYPE_FRAME_STATE};
    Expect(AppWait(&state) == XR_SUCCESS && XR_SUCCEEDED(AppBegin()), "Sequenced handshake failed");
    runtime.SetBeginResult(XR_ERROR_RUNTIME_FAILURE);
    for (int frame = 0; frame < 6; ++frame) {
        const auto start = std::chrono::steady_clock::now();
        const XrResult result = AppFrame(end_info);
        Expect(frame == 0 ? result == XR_SUCCESS : result == XR_ERROR_RUNTIME_FAILURE,
               "A persistent begin failure was hidden or changed");
        Expect(ElapsedMs(start) < 500.0, "A failing frame call blocked the application");
    }
    Expect(depthxr::TurboFrameTestPeer::AutoSuspended(), "Persistent failures did not suspend Turbo");
    runtime.SetBeginResult(XR_SUCCESS);
    ExpectHealthyFrames(runtime, 16, "Persistent failure recovery");
}

// Session end must not hang on a pending interlocked wait: it is released
// with a balancing begin and empty submit.
void TestSessionEndReleasesInterlockedWait() {
    FakeRuntime runtime;
    runtime.InterlockOffThreadWaits();
    TurboHarness harness(runtime, depthxr::TurboPacingMode::kAsync);
    const auto end_info = FrameEndInfo();
    Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_SUCCESS &&
               runtime.WaitForWaitEntered(1), "Session-end interlock test could not establish async pacing");
    const auto start = std::chrono::steady_clock::now();
    Expect(depthxr::TurboFrameTestPeer::EndFaultedSession() == XR_SUCCESS, "xrEndSession failed");
    const double elapsed = ElapsedMs(start);
    Expect(elapsed < 1500.0,
           "Session end waited " + std::to_string(elapsed) + "ms on an interlocked wait instead of releasing it");
    Expect(runtime.WaitForWaitExited(1, 0ms), "Session end left the interlocked worker wait outstanding");
    Expect(runtime.StackedWaits() == 0 && runtime.EndRejections() == 0,
           "Session-end balancing violated frame ordering");
}

// A wait that never returns cannot hang session teardown, and its late
// completion cannot publish into the next session's frame state.
void TestSessionEndWithStuckWaitIsBounded() {
    FakeRuntime runtime;
    TurboHarness harness(runtime, depthxr::TurboPacingMode::kAsync);
    runtime.BlockWait();
    const auto end_info = FrameEndInfo();
    Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_SUCCESS &&
               runtime.WaitForWaitEntered(1), "Stuck session-end test could not establish async pacing");
    Expect(!depthxr::TurboFrameTestPeer::DrainBounded(250ms), "A blocked wait reported completion");
    const auto worker = depthxr::TurboFrameTestPeer::WorkerCompletion();
    const auto start = std::chrono::steady_clock::now();
    Expect(depthxr::TurboFrameTestPeer::EndFaultedSession() == XR_SUCCESS, "xrEndSession failed");
    const double elapsed = ElapsedMs(start);
    Expect(elapsed < 6000.0, "Session teardown was not bounded by a stuck runtime wait");
    Expect(!depthxr::TurboFrameTestPeer::WorkerJoinable(),
           "Session teardown left the stuck async worker attached across session end");
    runtime.ReleaseWait();
    Expect(worker.valid() && worker.wait_for(2s) == std::future_status::ready,
           "Stuck wait never finished publishing its result after release");
    Expect(!depthxr::TurboFrameTestPeer::StaleCompletionPublished(),
           "A wait from an ended session published into the next session's state");
}

// After a session ended around a wait the runtime never returned (its future
// cleared by the bounded session teardown), xrDestroyInstance's worker stop
// must still be bounded: the worker is released, not joined.
void TestWorkerStopAfterStuckSessionEndIsBounded() {
    FakeRuntime runtime;
    TurboHarness harness(runtime, depthxr::TurboPacingMode::kAsync);
    runtime.BlockWait();
    const auto end_info = FrameEndInfo();
    Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_SUCCESS &&
               runtime.WaitForWaitEntered(1), "Stuck worker-stop test could not establish async pacing");
    const auto worker = depthxr::TurboFrameTestPeer::WorkerCompletion();
    Expect(depthxr::TurboFrameTestPeer::EndFaultedSession() == XR_SUCCESS, "xrEndSession failed");
    depthxr::TurboFrameTestPeer::ResetFrameState();
    Expect(depthxr::TurboFrameTestPeer::DrainBounded(0ms),
           "Session teardown should have dropped the stuck wait's frame future");
    const auto start = std::chrono::steady_clock::now();
    depthxr::TurboFrameTestPeer::StopWorker();
    const double elapsed = ElapsedMs(start);
    Expect(elapsed < 3000.0, "Stopping the Turbo worker joined a wait still inside the runtime");
    Expect(!depthxr::TurboFrameTestPeer::WorkerJoinable(), "The stuck Turbo worker was neither joined nor released");
    runtime.ReleaseWait();
    Expect(worker.valid() && worker.wait_for(2s) == std::future_status::ready,
           "Released worker never finished publishing its result after release");
    Expect(!depthxr::TurboFrameTestPeer::StaleCompletionPublished(),
           "A released worker published into a later session's state");
}

// An application may destroy a session it never ended while the runtime still
// holds Turbo's pipelined wait. The runtime's session is not destroyed under
// the thread inside it, and that thread, let go, does not stand in the way of
// the next session's waits.
int g_destroy_session_calls = 0;
XrResult XRAPI_CALL CountingDestroySession(XrSession) {
    ++g_destroy_session_calls;
    return XR_SUCCESS;
}

void TestDestroySessionWithStuckWaitKeepsTheRuntimeSession() {
    FakeRuntime runtime;
    TurboHarness harness(runtime, depthxr::TurboPacingMode::kAsync);
    runtime.HoldFirstWaits(1);
    const auto end_info = FrameEndInfo();
    Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_SUCCESS &&
               runtime.WaitForWaitEntered(1), "Stuck destroy test could not establish async pacing");
    const auto worker = depthxr::TurboFrameTestPeer::WorkerCompletion();
    g_destroy_session_calls = 0;
    const auto start = std::chrono::steady_clock::now();
    Expect(depthxr::TurboFrameTestPeer::DestroySession(TestSession(), &CountingDestroySession) == XR_SUCCESS,
           "xrDestroySession with a stuck Turbo wait did not report success");
    Expect(ElapsedMs(start) < 8000.0, "xrDestroySession was not bounded by a stuck runtime wait");
    Expect(g_destroy_session_calls == 0,
           "The runtime's session was destroyed under a thread still inside its xrWaitFrame");
    Expect(!depthxr::TurboFrameTestPeer::WorkerJoinable() && depthxr::TurboFrameTestPeer::AbandonedWaitPending(),
           "The worker stuck in the runtime was not let go at xrDestroySession");

    // The next session: its own wait, then a pipelined one on a new worker.
    depthxr::TurboFrameTestPeer::Prepare(depthxr::TurboPacingMode::kAsync, &FakeRuntime::WaitFrame,
                                         &FakeRuntime::BeginFrame, &FakeRuntime::EndFrame);
    depthxr::TurboFrameTestPeer::FreshSession();
    auto wait = std::async(std::launch::async, [] {
        XrFrameState state{XR_TYPE_FRAME_STATE};
        return AppWait(&state);
    });
    Expect(wait.wait_for(2s) == std::future_status::ready && wait.get() == XR_SUCCESS,
           "The next session's xrWaitFrame queued behind the wait left in the runtime");
    Expect(XR_SUCCEEDED(AppBegin()) &&
               depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_SUCCESS,
           "The next session's first frame failed");
    Expect(runtime.WaitForWaitExited(2), "The next session's pipelined wait never ran: no new worker was started");

    // The runtime lets the old wait go: it publishes nothing, and a session
    // destroyed after that goes to the runtime again.
    runtime.ReleaseWait();
    Expect(worker.valid() && worker.wait_for(2s) == std::future_status::ready,
           "The wait left in the runtime never finished after its release");
    Expect(!depthxr::TurboFrameTestPeer::AbandonedWaitPending(),
           "A wait that left the runtime still counted as inside it");
    Expect(depthxr::TurboFrameTestPeer::DestroySession(TestSession(), &CountingDestroySession) == XR_SUCCESS &&
               g_destroy_session_calls == 1,
           "A session with no wait left in the runtime was not destroyed in the runtime");
}

// P2: Restarting the SAME runtime session (xrEndSession -> xrBeginSession) while
// a detached Turbo async worker is still parked inside xrWaitFrame must NEVER
// issue a concurrent xrWaitFrame on that session. Once the old worker returns
// either an error (-16) or XR_SUCCESS, normal frame submission resumes cleanly.
XrResult XRAPI_CALL OkEndSessionStub(XrSession) { return XR_SUCCESS; }
XrResult XRAPI_CALL OkBeginSessionStub(XrSession, const XrSessionBeginInfo*) { return XR_SUCCESS; }

void TestSameSessionRestartDoesNotOverlapAbandonedTurboWait() {
    for (const bool late_succeeds : {false, true}) {
        const std::string tag = late_succeeds ? "P2 (late XR_SUCCESS)" : "P2 (late -16)";
        FakeRuntime runtime;
        TurboHarness harness(runtime, depthxr::TurboPacingMode::kAsync);
        runtime.HoldFirstWaits(1);
        const auto end_info = FrameEndInfo();
        Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_SUCCESS &&
                   runtime.WaitForWaitEntered(1),
               tag + ": could not establish async wait before EndSession");
        const auto worker = depthxr::TurboFrameTestPeer::WorkerCompletion();

        // EndSession detaches the blocked worker without joining; BeginSession
        // restarts the SAME session instance (no FreshSession/CreateSession).
        Expect(depthxr::TurboFrameTestPeer::EndSession(TestSession(), &OkEndSessionStub) == XR_SUCCESS,
               tag + ": EndSession failed");
        Expect(depthxr::TurboFrameTestPeer::AbandonedWaitPending(),
               tag + ": EndSession must retain abandoned wait ownership");
        Expect(depthxr::TurboFrameTestPeer::BeginSession(TestSession(), &OkBeginSessionStub) == XR_SUCCESS,
               tag + ": BeginSession failed");

        // While the old worker is still inside the runtime on this same session,
        // app waits must stay bounded with shouldRender=FALSE and ZERO overlap.
        for (int i = 0; i < 3; ++i) {
            XrFrameState st{XR_TYPE_FRAME_STATE};
            const auto t0 = std::chrono::steady_clock::now();
            Expect(AppWait(&st) == XR_SUCCESS, tag + ": synthetic WaitFrame failed");
            Expect(ElapsedMs(t0) < 500.0 && st.shouldRender == XR_FALSE,
                   tag + ": same-session wait while abandoned worker is parked must return bounded shouldRender=FALSE");
            Expect(XR_SUCCEEDED(AppBegin()), tag + ": synthetic BeginFrame failed");
            Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_SUCCESS,
                   tag + ": synthetic EndFrame failed");
        }
        Expect(runtime.MaxConcurrentWaits() == 1 && runtime.StackedWaits() == 0,
               tag + ": concurrent runtime xrWaitFrame issued while same-session abandoned worker was still inside runtime");

        // Release the parked worker with either XR_ERROR_SESSION_NOT_RUNNING or XR_SUCCESS.
        if (!late_succeeds) {
            runtime.SetWaitResult(XR_ERROR_SESSION_NOT_RUNNING, 1);
        }
        runtime.ReleaseWait();
        Expect(worker.valid() && worker.wait_for(2s) == std::future_status::ready,
               tag + ": abandoned worker never exited after release");

        // Next frame must resume normal runtime submission cleanly without stacking!
        const int ends_before = runtime.EndCalls();
        XrFrameState st{XR_TYPE_FRAME_STATE};
        Expect(AppWait(&st) == XR_SUCCESS && st.shouldRender == XR_TRUE,
               tag + ": post-release WaitFrame did not resume");
        Expect(XR_SUCCEEDED(AppBegin()) &&
                   depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_SUCCESS,
               tag + ": post-release frame failed");
        Expect(runtime.EndCalls() == ends_before + 1 && runtime.MaxConcurrentWaits() == 1 && runtime.StackedWaits() == 0,
               tag + ": post-release frame broke runtime ordering or wait exclusivity");
    }
}

// P7: Separate targeted regression coverage for strict isolated early hitch,
// submit-interlocked runtime recovery, persistent unresolved wait after Turbo
// suspension, and late return after multiple dropped frames.
void TestTurboP7StalledWaitScenarios() {
    // 1. Strict runtime with an isolated early hitch: learns strict ordering on
    //    the first probe, waits for the hitch, and stays on Async cleanly.
    {
        FakeRuntime runtime;
        TurboHarness harness(runtime, depthxr::TurboPacingMode::kAsync);
        const auto end_info = FrameEndInfo();
        Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_SUCCESS &&
                   runtime.WaitForWaitExited(1),
               "P7-strict: establish async");
        XrFrameState st{XR_TYPE_FRAME_STATE};
        Expect(AppWait(&st) == XR_SUCCESS && XR_SUCCEEDED(AppBegin()), "P7-strict: prep frame");
        runtime.BlockWait();
        Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_SUCCESS,
               "P7-strict: launch blocked wait");
        Expect(AppWait(&st) == XR_SUCCESS && XR_SUCCEEDED(AppBegin()), "P7-strict: app frame during hitch");
        auto rel = std::async(std::launch::async, [&] {
            std::this_thread::sleep_for(400ms);
            runtime.ReleaseWait();
        });
        Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_SUCCESS,
               "P7-strict: isolated hitch must succeed");
        rel.get();
        Expect(runtime.BeginRejections() == 1 && depthxr::TurboFrameTestPeer::WaitsBeforeBegin() &&
                   !depthxr::TurboFrameTestPeer::AutoSuspended(),
               "P7-strict: single probe learned strictness without suspending");
    }
    // 2. Submit-interlocked runtime: speculative begin succeeds and unblocks the
    //    off-thread wait without dropping frames or rejecting begins.
    {
        FakeRuntime runtime;
        runtime.InterlockOffThreadWaits();
        TurboHarness harness(runtime, depthxr::TurboPacingMode::kAsync);
        const auto end_info = FrameEndInfo();
        Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_SUCCESS &&
                   runtime.WaitForWaitEntered(1),
               "P7-interlocked: establish");
        XrFrameState st{XR_TYPE_FRAME_STATE};
        Expect(AppWait(&st) == XR_SUCCESS && XR_SUCCEEDED(AppBegin()), "P7-interlocked: frame 1");
        const int ends_before = runtime.EndCalls();
        Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_SUCCESS &&
                   runtime.EndCalls() == ends_before + 1 && runtime.BeginRejections() == 0,
               "P7-interlocked: interlocked submit must release wait without begin rejection");
    }
    // 3. Permanently unresolved wait after Turbo suspension + 4. Late return
    //    after multiple dropped frames: frames stay bounded, display times
    //    advance by >= period (never +1 ns stall), and forwarding resumes cleanly.
    {
        FakeRuntime runtime;
        TurboHarness harness(runtime, depthxr::TurboPacingMode::kAsync);
        depthxr::TurboFrameTestPeer::SetPolicy(depthxr::TurboPacingMode::kAsync,
                                               depthxr::TurboFrameTestPeer::Source::kProbing);
        const auto end_info = FrameEndInfo();
        Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_SUCCESS &&
                   runtime.WaitForWaitExited(1),
               "P7-drop: establish");
        XrFrameState st{XR_TYPE_FRAME_STATE};
        Expect(AppWait(&st) == XR_SUCCESS && XR_SUCCEEDED(AppBegin()), "P7-drop: prep");
        runtime.BlockWait();
        Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_SUCCESS &&
                   runtime.WaitForWaitEntered(2),
               "P7-drop: hold wait");
        Expect(AppWait(&st) == XR_SUCCESS && XR_SUCCEEDED(AppBegin()), "P7-drop: fabricated");
        XrFrameState prev{XR_TYPE_FRAME_STATE};
        Expect(AppWait(&prev) == XR_SUCCESS && prev.shouldRender == XR_FALSE, "P7-drop: first held poll");
        for (int i = 0; i < 6; ++i) {
            Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_SUCCESS,
                   "P7-drop: dropped end");
            Expect(XR_SUCCEEDED(AppBegin()), "P7-drop: dropped begin");
            XrFrameState cur{XR_TYPE_FRAME_STATE};
            Expect(AppWait(&cur) == XR_SUCCESS && cur.shouldRender == XR_FALSE, "P7-drop: held poll");
            Expect(cur.predictedDisplayTime - prev.predictedDisplayTime >= prev.predictedDisplayPeriod,
                   "P7-drop: held-wait synthetic frames must advance by full refresh period, not +1 ns");
            prev = cur;
        }
        Expect(depthxr::TurboFrameTestPeer::AutoSuspended(), "P7-drop: sustained hold must suspend Turbo");
        const int ends_before = runtime.EndCalls();
        runtime.ReleaseWait();
        Expect(runtime.WaitForWaitExited(2), "P7-drop: wait exited on late release");
        Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_SUCCESS &&
                   runtime.EndCalls() == ends_before + 1,
               "P7-drop: late return after multiple dropped frames must resume forwarding cleanly");
    }
}

// A failed xrWaitFrame on the application's own wait thread is counted there,
// but the pacing verdict it leads to is the frame thread's to change.
void TestWaitThreadFailuresAreActedOnByTheFrameThread() {
    FakeRuntime runtime;
    TurboHarness harness(runtime, depthxr::TurboPacingMode::kAsync);
    depthxr::TurboFrameTestPeer::SetPolicy(depthxr::TurboPacingMode::kAsync,
                                           depthxr::TurboFrameTestPeer::Source::kProbing);
    depthxr::TurboFrameTestPeer::EngageEffectiveTurbo();
    runtime.SetWaitResult(XR_ERROR_RUNTIME_FAILURE, 3);
    std::atomic<int> failed_waits{0};
    std::thread waiter([&failed_waits] {
        for (int i = 0; i < 3; ++i) {
            XrFrameState state{XR_TYPE_FRAME_STATE};
            if (AppWait(&state) == XR_ERROR_RUNTIME_FAILURE) ++failed_waits;
        }
    });
    waiter.join();
    Expect(failed_waits.load() == 3, "The runtime's wait failures did not reach the application");
    Expect(depthxr::TurboFrameTestPeer::PacingMode() == depthxr::TurboPacingMode::kAsync &&
               !depthxr::TurboFrameTestPeer::AutoSuspended(),
           "The wait thread changed the pacing verdict itself");
    const auto end_info = FrameEndInfo();
    Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_SUCCESS,
           "The frame after three failed waits was not submitted");
    Expect(depthxr::TurboFrameTestPeer::PacingMode() == depthxr::TurboPacingMode::kSequenced &&
               !depthxr::TurboFrameTestPeer::AutoSuspended(),
           "The frame thread did not act on three consecutive failed waits");
    Expect(depthxr::TurboFrameTestPeer::SequencedState() == depthxr::TurboFrameTestPeer::EngagingState() &&
               !depthxr::TurboFrameTestPeer::Handoff().active,
           "The fallback did not leave a clean sequenced handshake for the next wait");
}

void TestHealthyPipelineRetainsStrictOrder(depthxr::TurboPacingMode mode) {
    FakeRuntime runtime;
    TurboHarness harness(runtime, mode);
    const auto end_info = FrameEndInfo();
    Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_SUCCESS,
           "Healthy simulation could not establish pacing");
    XrFrameState state{XR_TYPE_FRAME_STATE};
    for (int frame = 0; frame < 2048; ++frame) {
        Expect(AppWait(&state) == XR_SUCCESS && XR_SUCCEEDED(AppBegin()) &&
                   depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_SUCCESS,
               "Healthy frame violated strict wait/begin/end ordering");
    }
    Expect(!depthxr::TurboFrameTestPeer::AutoSuspended() && runtime.MaxConcurrentWaits() == 1 &&
               runtime.StackedWaits() == 0 && runtime.BeginRejections() == 0 && runtime.EndRejections() == 0,
           "Healthy simulation tripped Safety or violated runtime frame ordering");
}

void TestStartupFailuresDoNotQuarantineTurbo() {
    FakeRuntime runtime;
    TurboHarness harness(runtime, depthxr::TurboPacingMode::kAsync);
    depthxr::TurboFrameTestPeer::BeforeFirstEngagement();
    runtime.SetEndResult(XR_ERROR_TIME_INVALID);
    const auto end_info = FrameEndInfo();
    for (int i = 0; i < 3; ++i) {
        Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_ERROR_TIME_INVALID,
               "Startup submission errors must still reach the app");
    }
    Expect(!depthxr::TurboFrameTestPeer::AutoSuspended(),
           "Startup errors before Turbo engages must not create a Turbo safety failure");
    Expect(runtime.WaitCalls() == 0, "Startup test must not have started a Turbo pipeline");
}

void TestSubmissionFailureRestartsStabilityWindow() {
    FakeRuntime runtime;
    TurboHarness harness(runtime, depthxr::TurboPacingMode::kAsync);
    depthxr::TurboFrameTestPeer::BeginStabilityCheck();
    runtime.SetEndResult(XR_ERROR_TIME_INVALID);
    const auto end_info = FrameEndInfo();
    depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info);
    Expect(depthxr::TurboFrameTestPeer::StillProbingAfterAnotherSecond(),
           "A failed submission must restart the 60-second stability window");
}

void TestAutoSubmissionErrorsTryBothModes() {
    FakeRuntime runtime;
    TurboHarness harness(runtime, depthxr::TurboPacingMode::kAsync);
    depthxr::TurboFrameTestPeer::SetPolicy(depthxr::TurboPacingMode::kAsync, depthxr::TurboFrameTestPeer::Source::kProbing);
    const auto end_info = FrameEndInfo();
    runtime.SetEndResult(XR_ERROR_TIME_INVALID);
    for (int i = 0; i < 3; ++i)
        depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info);
    Expect(!depthxr::TurboFrameTestPeer::AutoSuspended(), "Auto must try Sequenced after Async submission errors");
    Expect(depthxr::TurboFrameTestPeer::PacingMode() == depthxr::TurboPacingMode::kSequenced, "Auto failed to switch strategy");
    Expect(depthxr::TurboFrameTestPeer::SequencedState() == depthxr::TurboFrameTestPeer::EngagingState(),
           "Rejected Async submissions must still establish the Sequenced handshake");
    XrFrameState state{XR_TYPE_FRAME_STATE};
    Expect(AppWait(&state) == XR_SUCCESS && XR_SUCCEEDED(AppBegin()), "Sequenced retry handshake failed");
    for (int i = 0; i < 3; ++i) {
        depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info);
        Expect(depthxr::TurboFrameTestPeer::AutoSuspended() == (i == 2), "Sequenced must get its own three-error budget");
    }
}

void TestAutoHasNoRuntimeMappings() {
    FakeRuntime runtime;
    TurboHarness harness(runtime, depthxr::TurboPacingMode::kAsync);
    for (const auto* name : {"Pimax OpenXR", "SteamVR/OpenXR", "Oculus", "Varjo", "Unlisted runtime"}) {
        depthxr::TurboFrameTestPeer::ResolveAuto(name, "test-only aapvr Crystal headset");
        Expect(depthxr::TurboFrameTestPeer::PacingMode() == depthxr::TurboPacingMode::kAsync,
               "Every untested setup must start Async regardless of runtime/headset name");
    }
}

void TestExperimentalSubmitGate(bool release_before_timeout, bool failed_submit = false) {
    FakeRuntime runtime;
    runtime.BlockEnd();
    if (failed_submit) runtime.SetEndResult(XR_ERROR_RUNTIME_FAILURE);
    TurboHarness harness(runtime, depthxr::TurboPacingMode::kAsync);
    depthxr::TurboFrameTestPeer::Experiment(true);
    const auto end_info = FrameEndInfo();
    auto end = std::async(std::launch::async, [&] {
        return depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info);
    });
    Expect(runtime.WaitForEndEntered(1), "Experimental submit did not reach runtime");
    auto wait = std::async(std::launch::async, [] {
        XrFrameState state{XR_TYPE_FRAME_STATE};
        return AppWait(&state);
    });
    Expect(wait.wait_for(10ms) == std::future_status::timeout,
           "Experimental app wait did not wait behind submission");
    if (release_before_timeout) runtime.ReleaseEnd();
    Expect(wait.wait_for(2s) == std::future_status::ready && wait.get() == XR_SUCCESS,
           "Experimental app wait deadlocked or failed");
    if (!release_before_timeout) {
        Expect(runtime.WaitCalls() == 0, "Gate timeout bypassed the handoff and duplicated a real wait");
        runtime.ReleaseEnd();
    }
    Expect(end.wait_for(2s) == std::future_status::ready &&
           end.get() == (failed_submit ? XR_ERROR_RUNTIME_FAILURE : XR_SUCCESS), "Experimental submit failed");
    Expect(runtime.WaitForWaitExited(1) && runtime.MaxConcurrentWaits() == 1,
           "Experimental gate allowed duplicate runtime waits");
}

void TestExperimentalPredictionAndLimiter() {
    FakeRuntime runtime;
    TurboHarness harness(runtime, depthxr::TurboPacingMode::kAsync);
    depthxr::TurboFrameTestPeer::Experiment(false, 50);
    depthxr::TurboFrameTestPeer::PredictionFixture(true);
    XrFrameState state{XR_TYPE_FRAME_STATE};
    Expect(AppWait(&state) == XR_SUCCESS && state.predictedDisplayTime == 10'010'000'000,
           "Prediction dampening did not use runtime clock horizon");
    Expect(state.predictedDisplayPeriod == 11'111'111 && state.shouldRender == XR_TRUE,
           "Prediction dampening altered runtime period or visibility");
    const auto previous = state.predictedDisplayTime;
    depthxr::TurboFrameTestPeer::EndAppFrame(previous);
    Expect(AppWait(&state) == XR_SUCCESS && state.predictedDisplayTime == previous + 1,
           "Dampening broke monotonic predictions");
    depthxr::TurboFrameTestPeer::PredictionFixture(false);
    Expect(AppWait(&state) == XR_SUCCESS && state.predictedDisplayTime == 10'020'000'000,
           "Missing clock conversion must preserve runtime prediction");
    depthxr::TurboFrameTestPeer::Experiment(false, 100, 20);
    Expect(AppWait(&state) == XR_SUCCESS, "Limiter first wait failed");
    const auto start = std::chrono::steady_clock::now();
    Expect(AppWait(&state) == XR_SUCCESS && std::chrono::steady_clock::now() - start >= 40ms,
           "Experimental cap did not limit app frame cadence");
    depthxr::TurboFrameTestPeer::DisableEffectiveTurbo();
    Expect(AppWait(&state) == XR_SUCCESS, "Turbo-off wait with configured limiter failed");
    Expect(depthxr::TurboFrameTestPeer::LimiterReset(), "Experimental limiter remained armed after Turbo was disabled");
    depthxr::TurboFrameTestPeer::ResolveAuto("Experiment test", "Test headset");
    Expect(depthxr::TurboFrameTestPeer::IsForced() &&
           depthxr::TurboFrameTestPeer::PacingMode() == depthxr::TurboPacingMode::kAsync,
           "Experimental session must bypass Auto discovery");
}

void TestSequencedStallPolicySuspends() {
    FakeRuntime runtime;
    TurboHarness harness(runtime, depthxr::TurboPacingMode::kAsync);
    // Policy coverage is separate from strict frame-order simulation: the old
    // interlock fixture accepted Begin with no completed Wait and hid -37.
    depthxr::TurboFrameTestPeer::SetPolicy(depthxr::TurboPacingMode::kSequenced,
                                          depthxr::TurboFrameTestPeer::Source::kFallback);
    const auto now = std::chrono::steady_clock::now();
    Expect(!depthxr::TurboFrameTestPeer::HandleTimeout(now),
           "Sequenced pacing suspended on its first stall");
    Expect(!depthxr::TurboFrameTestPeer::HandleTimeout(now + 1ms),
           "Sequenced pacing suspended before its three-stall threshold");
    Expect(depthxr::TurboFrameTestPeer::HandleTimeout(now + 2ms) &&
               depthxr::TurboFrameTestPeer::AutoSuspended(),
           "Sequenced pacing did not auto-suspend at its safety threshold");
    Expect(runtime.Calls().empty(), "A policy-only test unexpectedly issued runtime calls");
}

// The guard on scripted times: a grace after engaging, extended by game hitches
// up to a cap, and "early" for the first ten seconds.
void TestProbeGuardScriptedTimes() {
    using depthxr::TurboProbeGuard;
    const auto t0 = TurboProbeGuard::Clock::time_point{} + 1000s;
    TurboProbeGuard guard;
    Expect(!guard.InGrace(t0) && !guard.Early(t0) && !guard.SinceEngaged(t0),
           "A guard that never engaged must count every stall");
    guard.AppFrame(t0, 500.0);
    Expect(!guard.InGrace(t0), "A hitch before engaging must not open a grace");
    guard.Engaged(t0);
    Expect(guard.InGrace(t0 + 250ms) && guard.InGrace(t0 + 1999ms) && !guard.InGrace(t0 + 2000ms),
           "The engagement grace must last two seconds");
    guard.AppFrame(t0 + 1500ms, 49.0);
    Expect(!guard.InGrace(t0 + 2100ms), "A healthy frame must not extend the grace");
    guard.AppFrame(t0 + 1800ms, 120.0);
    Expect(guard.InGrace(t0 + 2700ms) && !guard.InGrace(t0 + 2800ms),
           "A hitch must keep stalls uncounted for a second after it");
    guard.AppFrame(t0 + 4500ms, 300.0);
    Expect(guard.InGrace(t0 + 4999ms) && !guard.InGrace(t0 + 5000ms), "The grace must end five seconds in");
    guard.AppFrame(t0 + 6s, 300.0);
    Expect(!guard.InGrace(t0 + 6s + 1ms), "A hitch past the cap must not reopen the grace");
    Expect(guard.Early(t0 + 9999ms) && !guard.Early(t0 + 10s), "A fallback is early for ten seconds");
    guard.Engaged(t0 + 20s);
    Expect(guard.InGrace(t0 + 21s) && guard.Early(t0 + 25s), "A re-engagement must start a new grace");
    guard.Reset();
    Expect(!guard.InGrace(t0 + 21s) && !guard.Early(t0 + 21s), "A reset guard must count every stall");
}

// S4 (DCS on Pimax, Oct 29): async engaged as the game left its loading screen
// and the first two drains timed out within half a second, so Auto fell back
// the moment it engaged. Those stalls are not counted now; stalls that persist
// past the grace still fall back, and that fallback is early.
void TestAutoProbeGraceIgnoresEngagementStalls() {
    FakeRuntime runtime;
    TurboHarness harness(runtime, depthxr::TurboPacingMode::kAsync);
    using Peer = depthxr::TurboFrameTestPeer;
    Peer::SetPolicy(depthxr::TurboPacingMode::kAsync, Peer::Source::kProbing);
    Peer::ProbeGuardDefaults();
    const auto t0 = std::chrono::steady_clock::now();
    Peer::EngageProbe(t0);
    Expect(!Peer::HandleTimeout(t0 + 251ms) && !Peer::HandleTimeout(t0 + 503ms) &&
               Peer::PacingMode() == depthxr::TurboPacingMode::kAsync,
           "Two stalls in the first half second after engaging must not end the async probe");
    Expect(!Peer::HandleTimeout(t0 + 1900ms) && Peer::PacingMode() == depthxr::TurboPacingMode::kAsync,
           "A third stall inside the grace must not end the async probe");
    Expect(!Peer::HandleTimeout(t0 + 3s) && Peer::PacingMode() == depthxr::TurboPacingMode::kAsync,
           "The first counted stall must not end the probe on its own");
    Expect(!Peer::HandleTimeout(t0 + 3250ms) && Peer::PacingMode() == depthxr::TurboPacingMode::kSequenced &&
               !Peer::AutoSuspended() && Peer::FallbackEarly(),
           "Two counted stalls after the grace must fall back to sequenced, as an early fallback");

    // A game still hitching: stalls stay uncounted until a second after its
    // last hitch, never past five seconds.
    Peer::SetPolicy(depthxr::TurboPacingMode::kAsync, Peer::Source::kProbing);
    Peer::ProbeGuardDefaults();
    const auto t1 = t0 + 60s;
    Peer::EngageProbe(t1);
    Peer::ProbeAppFrame(t1 + 1800ms, 140.0);
    Peer::ProbeAppFrame(t1 + 2600ms, 90.0);
    Expect(!Peer::HandleTimeout(t1 + 2500ms) && !Peer::HandleTimeout(t1 + 3500ms) &&
               Peer::PacingMode() == depthxr::TurboPacingMode::kAsync,
           "Stalls while the game hitches must not count");
    Expect(!Peer::HandleTimeout(t1 + 3700ms) && Peer::PacingMode() == depthxr::TurboPacingMode::kAsync,
           "The first stall after the hitch grace must count, not fall back on its own");
    Expect(!Peer::HandleTimeout(t1 + 3800ms) && Peer::PacingMode() == depthxr::TurboPacingMode::kSequenced,
           "Two stalls after the hitch grace must fall back");

    // Past the early window, a fallback is ordinary evidence.
    Peer::SetPolicy(depthxr::TurboPacingMode::kAsync, Peer::Source::kProbing);
    Peer::ProbeGuardDefaults();
    const auto t2 = t0 + 120s;
    Peer::EngageProbe(t2);
    Expect(!Peer::HandleTimeout(t2 + 20s) && !Peer::HandleTimeout(t2 + 20100ms) &&
               Peer::PacingMode() == depthxr::TurboPacingMode::kSequenced && !Peer::FallbackEarly(),
           "A fallback twenty seconds in must not count as early");

    // Forced async keeps its plain safety threshold: no grace.
    Peer::SetPolicy(depthxr::TurboPacingMode::kAsync, Peer::Source::kForced);
    Peer::ProbeGuardDefaults();
    const auto t3 = t0 + 180s;
    Peer::EngageProbe(t3);
    for (int stall = 0; stall < 4; ++stall)
        Expect(!Peer::HandleTimeout(t3 + std::chrono::milliseconds(100 * (stall + 1))),
               "Forced async suspended before its five-stall threshold");
    Expect(Peer::HandleTimeout(t3 + 500ms) && Peer::AutoSuspended(),
           "Forced async stalls inside the probe grace must still suspend Turbo");
    Expect(runtime.Calls().empty(), "A policy-only test unexpectedly issued runtime calls");
}

// The real frame loop on an interlocking runtime (every off-thread wait stalls
// until the next submit) with the shipping grace: Auto still falls back to
// sequenced, a few seconds after engaging instead of two frames.
void TestInterlockedRuntimeAutoFallsBackAfterProbeGrace() {
    FakeRuntime runtime;
    runtime.InterlockOffThreadWaits();
    TurboHarness harness(runtime, depthxr::TurboPacingMode::kAsync);
    using Peer = depthxr::TurboFrameTestPeer;
    Peer::SetPolicy(depthxr::TurboPacingMode::kAsync, Peer::Source::kProbing);
    Peer::ProbeGuardDefaults();
    const auto start = std::chrono::steady_clock::now();
    const auto end_info = FrameEndInfo();
    Expect(Peer::ForwardEndFrame(TestSession(), &end_info) == XR_SUCCESS && runtime.WaitForWaitEntered(1),
           "Interlock grace test could not establish async pacing");
    int frames = 0;
    while (Peer::SequencedState() != Peer::ActiveState() && frames < 24) {
        Expect(AppFrame(end_info) == XR_SUCCESS, "An interlocked async frame failed during the probe grace");
        ++frames;
    }
    const double elapsed = ElapsedMs(start);
    Expect(Peer::PacingMode() == depthxr::TurboPacingMode::kSequenced &&
               Peer::SequencedState() == Peer::ActiveState() && !Peer::AutoSuspended(),
           "Auto did not fall back from an interlocked runtime after the probe grace (frames=" +
               std::to_string(frames) + ")");
    Expect(elapsed >= 2000.0 && elapsed < 4500.0 && frames >= 6,
           "The interlocked fallback took " + std::to_string(elapsed) + " ms over " + std::to_string(frames) +
               " frames; the grace is two seconds");
    Expect(Peer::FallbackEarly(), "A fallback seconds after engaging must be early");
    ExpectHealthyFrames(runtime, 32, "Interlocked fallback after the grace");
}

struct ScopedPacingSidecar {
    explicit ScopedPacingSidecar(const char* name) {
        char previous_value[1024]{};
        std::size_t size = 0;
        had_previous = getenv_s(&size, previous_value, sizeof(previous_value), "VECTORXR_RUNTIME_PACING_PATH") == 0 &&
                       size > 1;
        if (had_previous) previous = previous_value;
        path = std::filesystem::temp_directory_path() /
               ("vectorxr-turbo-" + std::string(name) + "-" + std::to_string(GetCurrentProcessId())) /
               "runtime-pacing.json";
        std::error_code ec;
        std::filesystem::remove_all(path.parent_path(), ec);
        _putenv_s("VECTORXR_RUNTIME_PACING_PATH", path.string().c_str());
    }
    ~ScopedPacingSidecar() {
        depthxr::TurboFrameTestPeer::FlushPacingWrites();
        depthxr::TurboFrameTestPeer::ForgetRuntime();
        _putenv_s("VECTORXR_RUNTIME_PACING_PATH", had_previous ? previous.c_str() : "");
        std::error_code ec;
        std::filesystem::remove_all(path.parent_path(), ec);
    }
    std::optional<depthxr::RuntimePacingObservation> Read() const {
        depthxr::TurboFrameTestPeer::FlushPacingWrites();
        const auto observations = depthxr::ReadRuntimePacingObservations(path);
        if (observations.size() != 1) return std::nullopt;
        return observations.front();
    }
    void Write(const depthxr::RuntimePacingObservation& observation) const {
        depthxr::TurboFrameTestPeer::FlushPacingWrites();
        std::error_code ec;
        std::filesystem::remove(path, ec);
        std::string error;
        Expect(depthxr::RecordRuntimePacingObservation(path, observation, &error), "Sidecar rewrite failed: " + error);
    }
    std::filesystem::path path;
    std::string previous;
    bool had_previous{false};
};

// An early fallback leaves a provisional sequenced verdict: the next session
// probes async again. A second early failure in a row lets the verdict stand,
// so a runtime that really interlocks is not probed every session.
void TestEarlyProbeFailureVerdictIsProvisional() {
    FakeRuntime runtime;
    TurboHarness harness(runtime, depthxr::TurboPacingMode::kAsync);
    ScopedPacingSidecar sidecar("early-probe");
    using Peer = depthxr::TurboFrameTestPeer;
    const std::string kRuntime = "Probe Test Runtime";
    const std::string kSystem = "probe-test headset";
    const auto t0 = std::chrono::steady_clock::now();

    Peer::ResolveAutoFor(kRuntime, kSystem);
    Expect(Peer::PacingMode() == depthxr::TurboPacingMode::kAsync && Peer::SourceIsProbing() && !Peer::Reprobing(),
           "A runtime without a verdict must probe async");
    Peer::EngageProbe(t0);
    Peer::HandleTimeout(t0 + 3s);
    Peer::HandleTimeout(t0 + 3100ms);
    Expect(Peer::PacingMode() == depthxr::TurboPacingMode::kSequenced && Peer::FallbackEarly() && Peer::VerdictPending(),
           "The probe did not fall back early");
    Expect(!sidecar.Read(), "An early fallback must not record anything before sequenced has run clean");
    Peer::StableMinute();
    auto recorded = sidecar.Read();
    Expect(recorded && recorded->mode == depthxr::TurboPacingMode::kSequenced && recorded->early_probe_failures == 1 &&
               recorded->source == "discovered" && recorded->stable_seconds >= 60,
           "An early fallback must record a provisional sequenced verdict (earlyProbeFailures=1)");
    Expect(depthxr::RuntimePacingReprobeReason(*recorded, VECTORXR_VERSION, "test",
                                               static_cast<std::int64_t>(recorded->test_started_at)).has_value(),
           "A provisional verdict must be due a re-probe");

    // Next session: re-probe; it fails early again, which is recorded at once.
    Peer::ResolveAutoFor(kRuntime, kSystem);
    Expect(Peer::PacingMode() == depthxr::TurboPacingMode::kAsync && Peer::SourceIsProbing() && Peer::Reprobing(),
           "A provisional sequenced verdict must be re-probed with async");
    const auto t1 = t0 + 60s;
    Peer::EngageProbe(t1);
    Expect(!Peer::HandleTimeout(t1 + 300ms), "A re-probe stall in the grace must not count");
    Peer::HandleTimeout(t1 + 2500ms);
    Peer::HandleTimeout(t1 + 2600ms);
    Expect(Peer::PacingMode() == depthxr::TurboPacingMode::kSequenced && Peer::SourceIsDiscovered() &&
               !Peer::VerdictPending() && !Peer::Reprobing(),
           "A failed re-probe must fall back to the recorded sequenced verdict at once");
    recorded = sidecar.Read();
    Expect(recorded && recorded->mode == depthxr::TurboPacingMode::kSequenced && recorded->early_probe_failures == 2 &&
               recorded->stable_seconds >= 60 && recorded->layer_version == VECTORXR_VERSION,
           "A second early failure must be recorded at once (earlyProbeFailures=2)");

    // The third session uses the verdict: no probing loop.
    Peer::ResolveAutoFor(kRuntime, kSystem);
    Expect(Peer::PacingMode() == depthxr::TurboPacingMode::kSequenced && Peer::SourceIsDiscovered() && !Peer::Reprobing(),
           "Two early failures in a row must let the sequenced verdict stand");
    Expect(runtime.Calls().empty(), "A policy-only test unexpectedly issued runtime calls");
}

// A sequenced verdict from another VectorXR version is re-probed once. A late
// failure confirms it (recorded at once, so the next session does not probe);
// an async that runs clean replaces it.
void TestSequencedVerdictReprobe() {
    FakeRuntime runtime;
    TurboHarness harness(runtime, depthxr::TurboPacingMode::kAsync);
    ScopedPacingSidecar sidecar("reprobe");
    using Peer = depthxr::TurboFrameTestPeer;
    const std::string kRuntime = "Reprobe Test Runtime";
    const std::string kSystem = "reprobe-test headset";
    depthxr::RuntimePacingObservation old;
    old.test_started_at = static_cast<std::uint64_t>(depthxr::RuntimeRelayUnixMilliseconds()) - 1000;
    old.runtime_name = kRuntime;
    old.runtime_version = "test";
    old.system_name = kSystem;
    old.vendor_id = 7;
    old.graphics_api = "D3D11";
    old.mode = depthxr::TurboPacingMode::kSequenced;
    old.source = "discovered";
    old.layer_version = "0.17.0";
    old.last_used_unix_seconds = 1;
    old.stable_seconds = 75;
    sidecar.Write(old);

    Peer::ResolveAutoFor(kRuntime, kSystem);
    Expect(Peer::PacingMode() == depthxr::TurboPacingMode::kAsync && Peer::Reprobing(),
           "A sequenced verdict from another version must be re-probed");
    const auto t0 = std::chrono::steady_clock::now();
    Peer::EngageProbe(t0);
    Peer::HandleTimeout(t0 + 30s);
    Peer::HandleTimeout(t0 + 30100ms);
    Expect(Peer::PacingMode() == depthxr::TurboPacingMode::kSequenced && !Peer::FallbackEarly(),
           "The late re-probe failure did not fall back");
    auto recorded = sidecar.Read();
    Expect(recorded && recorded->mode == depthxr::TurboPacingMode::kSequenced && recorded->early_probe_failures == 0 &&
               recorded->layer_version == VECTORXR_VERSION && recorded->stable_seconds == 75 &&
               recorded->test_started_at > old.test_started_at,
           "A late re-probe failure must re-record the sequenced verdict for this version at once");
    Peer::ResolveAutoFor(kRuntime, kSystem);
    Expect(Peer::PacingMode() == depthxr::TurboPacingMode::kSequenced && !Peer::Reprobing(),
           "A confirmed sequenced verdict must not be re-probed again");

    // Old again, and this time async runs clean for its minute.
    sidecar.Write(old);
    Peer::ResolveAutoFor(kRuntime, kSystem);
    Expect(Peer::Reprobing(), "The rewritten old verdict must be re-probed");
    Peer::StableMinute();
    recorded = sidecar.Read();
    Expect(recorded && recorded->mode == depthxr::TurboPacingMode::kAsync && recorded->early_probe_failures == 0,
           "A clean async re-probe must replace the sequenced verdict");
    Peer::ResolveAutoFor(kRuntime, kSystem);
    Expect(Peer::PacingMode() == depthxr::TurboPacingMode::kAsync && Peer::SourceIsDiscovered() && !Peer::Reprobing(),
           "The async verdict from the re-probe must be used");
    Expect(runtime.Calls().empty(), "A policy-only test unexpectedly issued runtime calls");
}

// The re-probe rule itself: only sequenced verdicts, each reason bounded.
void TestRuntimePacingReprobeReasons() {
    depthxr::RuntimePacingObservation verdict;
    verdict.mode = depthxr::TurboPacingMode::kSequenced;
    verdict.layer_version = "0.20.1";
    verdict.runtime_version = "1.2";
    constexpr std::int64_t now = 2'000'000'000'000;
    verdict.test_started_at = static_cast<std::uint64_t>(now - 1000);
    const auto reason = [&](const depthxr::RuntimePacingObservation& o, const std::string& layer = "0.20.1",
                            const std::string& rt = "1.2", std::int64_t at = 2'000'000'000'000) {
        return depthxr::RuntimePacingReprobeReason(o, layer, rt, at);
    };
    Expect(!reason(verdict), "A fresh sequenced verdict for this version and runtime must stand");
    auto o = verdict;
    o.early_probe_failures = 1;
    Expect(reason(o).has_value(), "One early failure must be re-probed");
    o.early_probe_failures = depthxr::kEarlyProbeFailureLimit;
    Expect(!reason(o), "Early failures at the limit must let the verdict stand");
    Expect(reason(verdict, "0.20.2").has_value(), "A verdict from another VectorXR version must be re-probed");
    Expect(reason(verdict, "0.20.1", "1.3").has_value(), "A runtime update must re-probe");
    Expect(!reason(verdict, "", "").has_value(), "Unknown versions are no reason to re-probe");
    o = verdict;
    o.layer_version.clear();
    o.runtime_version.clear();
    Expect(!reason(o), "A record without versions is no reason to re-probe");
    Expect(reason(verdict, "0.20.1", "1.2", now + depthxr::kReprobeAgeMs).has_value(),
           "A verdict older than 30 days must be re-probed");
    Expect(!reason(verdict, "0.20.1", "1.2", now + depthxr::kReprobeAgeMs - 2000),
           "A verdict younger than 30 days must stand");
    o = verdict;
    o.mode = depthxr::TurboPacingMode::kAsync;
    o.early_probe_failures = 1;
    Expect(!reason(o, "0.20.2", "1.3", now + 2 * depthxr::kReprobeAgeMs), "Async verdicts are never re-probed");

    // The new field round-trips, and records from before it read as zero.
    const auto path = std::filesystem::temp_directory_path() /
                      ("vectorxr-reprobe-reasons-" + std::to_string(GetCurrentProcessId())) / "runtime-pacing.json";
    std::error_code ec;
    std::filesystem::remove_all(path.parent_path(), ec);
    o = verdict;
    o.runtime_name = "Round Trip";
    o.source = "discovered";
    o.stable_seconds = 60;
    o.early_probe_failures = 1;
    std::string error;
    Expect(depthxr::RecordRuntimePacingObservation(path, o, &error), "Round-trip write failed: " + error);
    auto read = depthxr::ReadRuntimePacingObservations(path);
    Expect(read.size() == 1 && read.front().early_probe_failures == 1, "earlyProbeFailures did not round-trip");
    {
        std::ofstream legacy(path, std::ios::trunc);
        legacy << R"({"version":2,"observations":[{"testStartedAt":5,"runtimeName":"Legacy","mode":"sequenced",)"
               << R"("source":"discovered","stableSeconds":60}]})";
    }
    read = depthxr::ReadRuntimePacingObservations(path);
    Expect(read.size() == 1 && read.front().early_probe_failures == 0, "A legacy record must read zero early failures");
    std::filesystem::remove_all(path.parent_path(), ec);
}

} // namespace

// Frame Generation owns pacing through the layer's real hooks: Turbo yields,
// the runtime sees an ordered wait/begin/end pair per engaged app frame, and
// the OSD reports both features.
void TestFrameGenOwnsFramePacing() {
    FakeRuntime runtime;
    // A new session: the runtime has no frame open, and Turbo owns none.
    runtime.NoOpenFrame();
    TurboHarness harness(runtime, depthxr::TurboPacingMode::kSequenced);
    depthxr::TurboFrameTestPeer::FreshSession();
    int executes = 0;
    depthxr::TurboFrameTestPeer::PrepareFrameGen(
        TestSession(), [&](const void*, std::string&) { return std::make_unique<FgGpu>(&executes); },
        {FgFormats, FgCreate, FgDestroy, FgImages, FgAcquire, FgWait, FgRelease});
    Expect(depthxr::TurboFrameTestPeer::FrameGenOwnsPacing(), "Frame Generation should own pacing with a backend");
    Expect(!depthxr::TurboFrameTestPeer::TurboInterceptionRequired() && !depthxr::TurboFrameTestPeer::TurboConfigured(),
           "Turbo must yield to Frame Generation for the session");

    const XrSwapchain left = reinterpret_cast<XrSwapchain>(0x71), right = reinterpret_cast<XrSwapchain>(0x72);
    auto& framegen = depthxr::TurboFrameTestPeer::FrameGen();
    framegen.TrackSwapchain(left, kFrameGenFormat, 1, XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT);
    framegen.TrackSwapchain(right, kFrameGenFormat, 1, XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT);
    std::array<XrCompositionLayerProjectionView, 2> views{};
    for (int eye = 0; eye < 2; ++eye) {
        views[eye] = {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW};
        views[eye].pose.orientation.w = 1.0f;
        views[eye].fov = {-0.8f, 0.8f, 0.8f, -0.8f};
        views[eye].subImage.swapchain = eye ? right : left;
        views[eye].subImage.imageRect = {{0, 0}, {1024, 1024}};
    }
    XrCompositionLayerProjection projection{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    projection.viewCount = 2;
    projection.views = views.data();
    const auto* layer = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&projection);

    auto frame = [&] {
        XrFrameState state{XR_TYPE_FRAME_STATE};
        Expect(AppWait(&state) == XR_SUCCESS, "Frame Generation app wait failed");
        Expect(AppBegin() == XR_SUCCESS, "Frame Generation app begin failed");
        framegen.NoteRelease(left, 1);
        framegen.NoteRelease(right, 1);
        XrFrameEndInfo info = FrameEndInfo();
        info.displayTime = state.predictedDisplayTime;
        info.layerCount = 1;
        info.layers = &layer;
        Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &info) == XR_SUCCESS,
               "Frame Generation app end failed");
        return state;
    };

    for (int i = 0; i < 2; ++i) {
        Expect(frame().predictedDisplayPeriod == kFrameGenPeriod, "Frame Generation passes through until steady");
    }
    Expect(runtime.WaitCalls() == 2 && runtime.EndCalls() == 2, "Pass-through frames make one runtime frame each");
    const XrFrameState engaged = frame();
    if (engaged.predictedDisplayPeriod != 2 * kFrameGenPeriod) {
        const auto st = framegen.Status();
        Expect(false, "Engaged app sees a doubled period (got=" + std::to_string(engaged.predictedDisplayPeriod) +
                          ", state=" + depthxr::ToString(st.state) + ", reason=" + st.reason +
                          ", abandoned=" + std::to_string(framegen.PresenterAbandoned()) + ")");
    }
    Expect(runtime.WaitCalls() == 4 && runtime.BeginCalls() == 4 && runtime.EndCalls() == 4 && executes == 1,
           "An engaged app frame makes two runtime frames and one generation");
    frame();
    const std::vector<RuntimeCall> calls = runtime.Calls();
    const std::vector<RuntimeCall> tail(calls.end() - 6, calls.end());
    const std::vector<RuntimeCall> pair{RuntimeCall::kWait, RuntimeCall::kBegin, RuntimeCall::kEnd,
                                        RuntimeCall::kWait, RuntimeCall::kBegin, RuntimeCall::kEnd};
    Expect(tail == pair, "Engaged frames must reach the runtime as wait/begin/end twice in order");
    Expect(runtime.MaxConcurrentWaits() == 1 && runtime.ValidStructs(), "Runtime waits never overlapped");
    // The strict runtime's rules hold for Frame Generation's frames too: no
    // wait stacked on a waited, unbegun frame, and no begin or end out of order.
    Expect(runtime.StackedWaits() == 0 && runtime.BeginRejections() == 0 && runtime.EndRejections() == 0,
           "Frame Generation broke the runtime's frame-call order");

    const auto snapshot = depthxr::TurboFrameTestPeer::Snapshot();
    Expect(snapshot.turbo == "Paused for Frame Generation", "OSD should show Turbo yielding");
    Expect(snapshot.modules.find("Frame Gen") != std::string::npos && snapshot.framegen.rfind("On  /  Interpolate", 0) == 0,
           "OSD should list and describe active Frame Generation");
    Expect(snapshot.framegen_session && snapshot.framegen_badge == "ON", "OSD should show Frame Generation on beside FPS");
    depthxr::TurboFrameTestPeer::StopFrameGen();
    Expect(!depthxr::TurboFrameTestPeer::FrameGenOwnsPacing(), "Stopping Frame Generation returns pacing");
}

// Every settings reload while Frame Generation owns pacing resolves Turbo as
// configured (on here) and forces it off again. That must stay inert: no
// Turbo engage or disengage transition, no recovery record or fault, no
// frame interception, and the runtime keeps getting Frame Generation's
// frames in order.
void TestConfigReloadWhileFrameGenOwnsPacing(bool test_first_save = false) {
    const auto recovery = std::filesystem::temp_directory_path() /
                          ("vectorxr-fg-reload-" + std::to_string(GetCurrentProcessId()));
    std::filesystem::remove_all(recovery);
    FakeRuntime runtime;
    runtime.NoOpenFrame();
    TurboHarness harness(runtime, depthxr::TurboPacingMode::kSequenced);
    depthxr::TurboFrameTestPeer::FreshSession();
    depthxr::TurboFrameTestPeer::ConfigureRecovery(recovery);
    int executes = 0;
    depthxr::TurboFrameTestPeer::PrepareFrameGen(
        TestSession(), [&](const void*, std::string&) { return std::make_unique<FgGpu>(&executes); },
        {FgFormats, FgCreate, FgDestroy, FgImages, FgAcquire, FgWait, FgRelease});
    Expect(depthxr::TurboFrameTestPeer::FrameGenOwnsPacing() && depthxr::TurboFrameTestPeer::TurboYielded(),
           "Reload test: Frame Generation should own pacing with Turbo yielded");

    const XrSwapchain left = reinterpret_cast<XrSwapchain>(0x81), right = reinterpret_cast<XrSwapchain>(0x82);
    auto& framegen = depthxr::TurboFrameTestPeer::FrameGen();
    framegen.TrackSwapchain(left, kFrameGenFormat, 1, XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT);
    framegen.TrackSwapchain(right, kFrameGenFormat, 1, XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT);
    std::array<XrCompositionLayerProjectionView, 2> views{};
    for (int eye = 0; eye < 2; ++eye) {
        views[eye] = {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW};
        views[eye].pose.orientation.w = 1.0f;
        views[eye].fov = {-0.8f, 0.8f, 0.8f, -0.8f};
        views[eye].subImage.swapchain = eye ? right : left;
        views[eye].subImage.imageRect = {{0, 0}, {1024, 1024}};
    }
    XrCompositionLayerProjection projection{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    projection.viewCount = 2;
    projection.views = views.data();
    const auto* layer = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&projection);
    auto frame = [&] {
        XrFrameState state{XR_TYPE_FRAME_STATE};
        Expect(AppWait(&state) == XR_SUCCESS, "Reload test: app wait failed");
        Expect(AppBegin() == XR_SUCCESS, "Reload test: app begin failed");
        framegen.NoteRelease(left, 1);
        framegen.NoteRelease(right, 1);
        XrFrameEndInfo info = FrameEndInfo();
        info.displayTime = state.predictedDisplayTime;
        info.layerCount = 1;
        info.layers = &layer;
        Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &info) == XR_SUCCESS,
               "Reload test: app end failed");
        return state;
    };
    for (int i = 0; i < 3; ++i) frame();
    Expect(executes >= 1, "Reload test: Frame Generation did not engage");

    // Turbo on for every application, as a user who had it on would have;
    // Frame Generation stays on at 2x.
    depthxr::ConfigDocument config;
    config.core.enabled = true;
    config.turbo.enabled = true;
    config.turbo.pacing_mode = depthxr::TurboPacingSetting::kSequenced;
    config.turbo.metrics_mode = depthxr::TurboMetricsMode::kOff;
    config.framegen.enabled = true;
    config.framegen.defaults.multiplier = depthxr::FrameGenMultiplier::k2;
    for (int reload = 0; reload < 3; ++reload) {
        config.core.osd.opacity = 80 + reload; // a different document each time
        depthxr::TurboFrameTestPeer::ReloadConfig(config);
        Expect(!depthxr::TurboFrameTestPeer::TurboConfigured() && depthxr::TurboFrameTestPeer::TurboYielded(),
               "A reload while Frame Generation owns pacing turned Turbo back on");
        Expect(!depthxr::TurboFrameTestPeer::TurboInterceptionRequired(),
               "A reload while Frame Generation owns pacing armed Turbo's frame interception");
        for (int i = 0; i < 2; ++i) {
            const XrFrameState state = frame();
            Expect(state.predictedDisplayPeriod == 2 * kFrameGenPeriod,
                   "Frame Generation stopped pacing the app after a reload");
        }
        Expect(!depthxr::TurboFrameTestPeer::TurboEffective(), "A reload engaged Turbo under Frame Generation");
    }
    if (test_first_save) { /* Core uses a single settings.json path. */ }
    Expect(depthxr::TurboFrameTestPeer::FailureReason().empty(),
           "A reload while Frame Generation owns pacing recorded a Turbo fault");
    Expect(!depthxr::TurboFrameTestPeer::Handoff().active && depthxr::TurboFrameTestPeer::SequencedState() == 0,
           "A reload while Frame Generation owns pacing left a Turbo pipeline behind");
    bool recovery_written = false;
    std::error_code error;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(recovery, error)) {
        recovery_written |= entry.is_regular_file();
    }
    Expect(!recovery_written, "A reload while Frame Generation owns pacing wrote a Turbo recovery record");
    Expect(runtime.MaxConcurrentWaits() == 1 && runtime.StackedWaits() == 0 && runtime.BeginRejections() == 0 &&
               runtime.EndRejections() == 0,
           "Frame Generation's frames broke the runtime's call order across reloads");
    Expect(depthxr::TurboFrameTestPeer::Snapshot().turbo == "Paused for Frame Generation",
           "The OSD lost Turbo's paused-for-Frame-Generation state across reloads");
    depthxr::TurboFrameTestPeer::StopFrameGen();
    std::filesystem::remove_all(recovery, error);
}

// velocity7's Star Citizen launch after a normal exit logged "frame cadence
// stabilized; pipelining engages" right before the recovery block that kept
// Turbo off, and nothing when the app's Turbo Safety clear let Turbo retry.
void TestRecoveryBlockLogsWhatTurboDoes() {
    FakeRuntime runtime;
    TurboHarness harness(runtime, depthxr::TurboPacingMode::kAsync);
    const auto directory = std::filesystem::temp_directory_path() /
                           ("vxr-recovery-log-" + std::to_string(GetCurrentProcessId()));
    std::error_code error;
    std::filesystem::remove_all(directory, error);
    std::filesystem::create_directories(directory / "recovery");
    depthxr::TurboFrameTestPeer::StartLog(directory / "recovery.log");
    depthxr::TurboFrameTestPeer::ConfigureRecovery(directory / "recovery");
    // An earlier process of this setup ended with Turbo armed. Process ids
    // are multiples of four, so this one never runs.
    const auto marker = directory / "recovery" / "4294967291-1-1.json";
    std::ofstream(marker) << R"({"version": 1, "fingerprint": "turbo-frame-failure-simulation", "state": "armed", )"
                          << R"("processCreated": "1", "processId": 4294967291, "updatedAtUnixMilliseconds": 1})";
    depthxr::TurboFrameTestPeer::CadenceJustStabilized();
    const auto end_info = FrameEndInfo();
    Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_SUCCESS,
           "A frame under a recovery block failed");
    std::string text = depthxr::TurboFrameTestPeer::Log();
    Expect(text.find("Turbo recovery: The previous Turbo session ended without a clean shutdown") != std::string::npos,
           "The recovery block was not logged");
    Expect(text.find("pipelining engages") == std::string::npos,
           "A recovery block that keeps Turbo off logged that pipelining engages");

    std::filesystem::remove(marker); // The app's Turbo Safety clear.
    Expect(AppFrame(end_info) == XR_SUCCESS, "The frame after the app's clear failed");
    text = depthxr::TurboFrameTestPeer::Log();
    Expect(text.find("Turbo recovery block cleared via the VectorXR app; Turbo retries.") != std::string::npos,
           "The app's clear of the recovery block was not logged");
    Expect(text.find("Turbo mode enabled via") == std::string::npos && text.find("Turbo mode disabled via") == std::string::npos,
           "The app's clear was logged as a toggle press");
    depthxr::TurboFrameTestPeer::ConfigureRecovery({});
    depthxr::TurboFrameTestPeer::ReleaseLog(directory / "released.log");
    std::filesystem::remove_all(directory, error);
}

// Every FG session's flight recorder ended with the presenter's runtime.wait
// open: xrDestroySession stopped it before the presenter was torn down.
bool g_recorder_running_at_runtime_destroy = false;
XrResult XRAPI_CALL RecordingDestroySession(XrSession) {
    g_recorder_running_at_runtime_destroy = depthxr::TurboFrameTestPeer::RecorderRunning();
    return XR_SUCCESS;
}

void TestDestroySessionRecordsUntilTheSessionIsGone() {
    FakeRuntime runtime;
    TurboHarness harness(runtime, depthxr::TurboPacingMode::kAsync);
    const auto directory = std::filesystem::temp_directory_path() /
                           ("vxr-destroy-recorder-" + std::to_string(GetCurrentProcessId()));
    std::error_code error;
    std::filesystem::remove_all(directory, error);
    depthxr::TurboFrameTestPeer::StartRecorder(directory / "frame.log");
    Expect(depthxr::TurboFrameTestPeer::RecorderRunning(), "The flight recorder did not start");
    Expect(depthxr::TurboFrameTestPeer::DestroySession(TestSession(), &RecordingDestroySession) == XR_SUCCESS,
           "xrDestroySession failed");
    Expect(g_recorder_running_at_runtime_destroy,
           "xrDestroySession stopped the flight recorder before the runtime's session (and FG's presenter) was gone");
    Expect(!depthxr::TurboFrameTestPeer::RecorderRunning(), "xrDestroySession left the flight recorder running");
    depthxr::TurboFrameTestPeer::EndRecorder();
    depthxr::TurboFrameTestPeer::ReleaseLog(directory / "released.log");
    std::filesystem::remove_all(directory, error);
}

// DCS ends a session with xrEndSession, then xrDestroySession. A presenter
// thread the runtime still holds after its xrEndSession is stopped or left
// behind at xrDestroySession: xrEndSession must not stop the recorder first.
XrResult XRAPI_CALL EndedSession(XrSession) { return XR_SUCCESS; }

void TestEndSessionRecordsAPresenterLeftInTheRuntime() {
    FakeRuntime runtime;
    TurboHarness harness(runtime, depthxr::TurboPacingMode::kAsync);
    const auto directory = std::filesystem::temp_directory_path() /
                           ("vxr-end-recorder-" + std::to_string(GetCurrentProcessId()));
    std::error_code error;
    std::filesystem::remove_all(directory, error);
    depthxr::TurboFrameTestPeer::StartRecorder(directory / "frame.log");
    depthxr::TurboFrameTestPeer::HoldPresenterInRuntime(true, std::chrono::milliseconds(40));
    Expect(depthxr::TurboFrameTestPeer::EndSession(TestSession(), &EndedSession) == XR_SUCCESS, "xrEndSession failed");
    Expect(depthxr::TurboFrameTestPeer::RecorderRunning(),
           "xrEndSession stopped the flight recorder while Frame Generation's presenter was still in the runtime");
    // The runtime lets the thread go; xrDestroySession tears it down.
    depthxr::TurboFrameTestPeer::HoldPresenterInRuntime(false, std::chrono::milliseconds(2000));
    g_recorder_running_at_runtime_destroy = false;
    Expect(depthxr::TurboFrameTestPeer::DestroySession(TestSession(), &RecordingDestroySession) == XR_SUCCESS,
           "xrDestroySession failed");
    Expect(g_recorder_running_at_runtime_destroy, "The flight recorder stopped before the runtime's xrDestroySession");
    Expect(!depthxr::TurboFrameTestPeer::RecorderRunning(), "xrDestroySession left the flight recorder running");

    // A presenter that stopped: xrEndSession still stops the recorder.
    depthxr::TurboFrameTestPeer::StartRecorder(directory / "frame.log");
    Expect(depthxr::TurboFrameTestPeer::EndSession(TestSession(), &EndedSession) == XR_SUCCESS, "xrEndSession failed");
    Expect(!depthxr::TurboFrameTestPeer::RecorderRunning(), "xrEndSession left the flight recorder running");
    depthxr::TurboFrameTestPeer::EndRecorder();
    depthxr::TurboFrameTestPeer::ReleaseLog(directory / "released.log");
    std::filesystem::remove_all(directory, error);
}

// A settings refresh runs on whichever thread loaded the settings (often the
// config watcher's), while the frame thread polls the metrics binding's edge
// detector without the lock: the reset a refresh asks for happens on the
// frame thread.
void TestMetricsBindingResetWaitsForTheFrameThread() {
    FakeRuntime runtime;
    TurboHarness harness(runtime, depthxr::TurboPacingMode::kAsync);
    depthxr::TurboFrameTestPeer::ArmMetricsBinding();
    depthxr::ConfigDocument config;
    config.version = 3; // Metrics capture "always", where the harness had it off.
    depthxr::TurboFrameTestPeer::ReloadConfig(config);
    Expect(depthxr::TurboFrameTestPeer::MetricsBindingArmed(),
           "A settings refresh reset the metrics binding's state outside the frame thread");
    Expect(!depthxr::TurboFrameTestPeer::PollMetricsBinding() && !depthxr::TurboFrameTestPeer::MetricsBindingArmed(),
           "The frame thread did not apply the reset a metrics setting change asked for");
}

// The debug "Frame pacing" line read FG's game-facing xrEndFrame (FG holding
// the game to its rate, 59-118 ms in MSFS) as runtimeEndFrame, a runtime
// stall, and printed Turbo's async handoff counters with Turbo off.
void TestFramePacingLineUnderFrameGen() {
    FakeRuntime runtime;
    TurboHarness harness(runtime, depthxr::TurboPacingMode::kAsync);
    const auto directory = std::filesystem::temp_directory_path() /
                           ("vxr-pacing-line-" + std::to_string(GetCurrentProcessId()));
    std::error_code error;
    std::filesystem::remove_all(directory, error);
    depthxr::TurboFrameTestPeer::StartRecorder(directory / "pacing.log");
    depthxr::TurboFrameTestPeer::PacingWindow(true, false);
    std::string text = depthxr::TurboFrameTestPeer::Log();
    Expect(text.find("framegen=1, frameGenEndFrame avg/max=") != std::string::npos,
           "Under Frame Generation the pacing line should name FG's xrEndFrame");
    Expect(text.find("runtimeEndFrame") == std::string::npos && text.find("asyncHandoff") == std::string::npos,
           "Under Frame Generation the pacing line printed Turbo's runtime fields");
    depthxr::TurboFrameTestPeer::PacingWindow(false, false);
    text = depthxr::TurboFrameTestPeer::Log();
    Expect(text.find("runtimeEndFrame avg/max=") != std::string::npos && text.find("asyncHandoff") == std::string::npos,
           "With Turbo off the pacing line should keep the runtime's fields and leave out async handoffs");
    depthxr::TurboFrameTestPeer::PacingWindow(false, true);
    text = depthxr::TurboFrameTestPeer::Log();
    Expect(text.find("asyncHandoff") != std::string::npos, "An engaged async pipeline should report its handoffs");
    depthxr::TurboFrameTestPeer::SessionSettingsAfterYield();
    text = depthxr::TurboFrameTestPeer::Log();
    Expect(text.find("Turbo session settings (unused: Frame Generation paces this session): application=") !=
               std::string::npos,
           "After Turbo yielded to Frame Generation, its session settings were logged as if in use");
    depthxr::TurboFrameTestPeer::EndRecorder();
    depthxr::TurboFrameTestPeer::ReleaseLog(directory / "released.log");
    std::filesystem::remove_all(directory, error);
}

// xrDestroySpace was forwarded before the layer let the space go: another
// thread could still take it as Pivot's anchor and locate it after the
// runtime destroyed it, and a space created meanwhile under the same handle
// lost its tracking to the late cleanup.
bool g_space_known_at_runtime_destroy = true;
XrResult XRAPI_CALL CheckingDestroySpace(XrSpace space) {
    g_space_known_at_runtime_destroy = depthxr::TurboFrameTestPeer::SpaceKnown(space);
    return XR_SUCCESS;
}
XrResult XRAPI_CALL RefusingDestroySpace(XrSpace) { return XR_ERROR_RUNTIME_FAILURE; }

void TestDestroySpaceLetsGoBeforeTheRuntime() {
    FakeRuntime runtime;
    TurboHarness harness(runtime, depthxr::TurboPacingMode::kAsync);
    const XrSpace space = reinterpret_cast<XrSpace>(static_cast<std::uintptr_t>(0x5150));
    depthxr::TurboFrameTestPeer::TrackSpaceAsAnchor(space);
    Expect(depthxr::TurboFrameTestPeer::DestroySpace(space, &CheckingDestroySpace) == XR_SUCCESS, "xrDestroySpace failed");
    Expect(!g_space_known_at_runtime_destroy,
           "The layer still tracked the space, as Pivot's anchor, while the runtime destroyed it");
    depthxr::TurboFrameTestPeer::TrackSpaceAsAnchor(space);
    Expect(depthxr::TurboFrameTestPeer::DestroySpace(space, &RefusingDestroySpace) == XR_ERROR_RUNTIME_FAILURE,
           "A refused xrDestroySpace must reach the application");
    Expect(depthxr::TurboFrameTestPeer::SpaceTrackedAsLocal(space),
           "A space the runtime refused to destroy lost its classification");
    Expect(depthxr::TurboFrameTestPeer::DestroySpace(space, &CheckingDestroySpace) == XR_SUCCESS &&
               !depthxr::TurboFrameTestPeer::SpaceTrackedAsLocal(space),
           "Cleaning up the test space failed");
    depthxr::TurboFrameTestPeer::ForgetAnchor();
}

std::size_t Occurrences(const std::string& text, const std::string& needle) {
    std::size_t count = 0;
    for (std::size_t at = text.find(needle); at != std::string::npos; at = text.find(needle, at + needle.size())) {
        ++count;
    }
    return count;
}

// --- Quadviews sessions that began in stereo -------------------------------------

// Why a session with Quadviews on began in stereo. A game that did not enable
// XR_VARJO_quad_views (DCS without Use Quad View) cannot select quad views, so
// restarting it alone changes nothing; the restart advice is for a game that
// could select them but was not offered them.
void TestQuadViewsInactiveReasons() {
    const std::string not_enabled(depthxr::QuadViewsInactiveReason(false, true));
    Expect(not_enabled.find("did not enable XR_VARJO_quad_views") != std::string::npos &&
               not_enabled.find("restarting alone will not change this") != std::string::npos &&
               depthxr::QuadViewsInactiveReason(false, false) == not_enabled,
           "A game that cannot select quad views was not told so");
    const std::string not_offered(depthxr::QuadViewsInactiveReason(true, false));
    Expect(not_offered.find("not offered") != std::string::npos && not_offered.find("restart the app") != std::string::npos,
           "A game that was not offered quad views lost the restart advice");
    const std::string chose_stereo(depthxr::QuadViewsInactiveReason(true, true));
    Expect(chose_stereo.find("chose stereo") != std::string::npos && chose_stereo.find("restart") == std::string::npos,
           "A game that was offered quad views and chose stereo was told to restart");
}

// The OSD tags Quadviews only while quad views can be rendered: before the
// session begins, or once it began with the foveated inset. A Quadviews session
// that began in stereo is not tagged.
void TestQuadViewsOsdTagFollowsBegunConfiguration() {
    using Peer = depthxr::TurboFrameTestPeer;
    const auto tagged = [](std::optional<XrViewConfigurationType> begun) {
        return Peer::QuadViewsSessionModules(begun).find("Quadviews") != std::string::npos;
    };
    Expect(tagged(std::nullopt), "A Quadviews session was not tagged before it began");
    Expect(tagged(XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO_WITH_FOVEATED_INSET),
           "A session that began with the foveated inset was not tagged Quadviews");
    Expect(!tagged(XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO),
           "A Quadviews session that began in stereo was tagged Quadviews");
}

// --- Native Varjo foveation diagnostics ------------------------------------------

// The focus views' FOV a fake Varjo runtime locates for every display time.
constexpr XrFovf kVarjoFocusFov{-0.3f, 0.3f, 0.25f, -0.25f};
int g_varjo_ends = 0;

XrResult XRAPI_PTR VarjoLocateViews(XrSession, const XrViewLocateInfo*, XrViewState* state, std::uint32_t capacity,
                                    std::uint32_t* count, XrView* views) {
    // Located and tracked, as the runtime says (a view state of 0 would be
    // views it left untouched).
    if (state) {
        state->viewStateFlags = XR_VIEW_STATE_ORIENTATION_VALID_BIT | XR_VIEW_STATE_POSITION_VALID_BIT |
                                XR_VIEW_STATE_ORIENTATION_TRACKED_BIT | XR_VIEW_STATE_POSITION_TRACKED_BIT;
    }
    *count = 4;
    if (capacity < 4) return capacity ? XR_ERROR_SIZE_INSUFFICIENT : XR_SUCCESS;
    for (std::uint32_t view = 0; view < 4; ++view) {
        views[view].pose = {{0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, 0.0f}};
        views[view].fov = view < 2 ? XrFovf{-0.9f, 0.9f, 0.9f, -0.9f} : kVarjoFocusFov;
    }
    return XR_SUCCESS;
}
// PimaxXR 0.4.4 with enable_quad_views, for an application named "DCS World"
// (instance.cpp's m_needFocusFovCorrectionQuirk): each quad xrLocateViews
// keeps the focus FOVs it returned for that displayTime (space.cpp,
// insert_or_assign), and xrEndFrame shows the focus views with those instead
// of the submitted ones (frame.cpp), the periphery with the submitted ones.
// Its focus follows the gaze only when the locate asks for foveated
// rendering (prefer_foveated_rendering is off by default).
constexpr XrFovf kPimaxPeripheryFov{-0.9f, 0.9f, 0.9f, -0.9f};
constexpr XrFovf kPimaxFixedFocusFov{-0.3f, 0.3f, 0.3f, -0.3f};
constexpr XrFovf kPimaxGazeFocusFov{-0.1f, 0.5f, 0.35f, -0.25f};
struct PimaxDcsStandIn {
    std::map<XrTime, std::pair<XrFovf, XrFovf>> focus_for_time;
    std::map<XrTime, int> quad_locates;
    std::array<XrFovf, 4> shown{};
    int ends = 0;
};
PimaxDcsStandIn g_pimax_dcs;
XrResult XRAPI_PTR PimaxDcsLocateViews(XrSession, const XrViewLocateInfo* info, XrViewState* state,
                                       std::uint32_t capacity, std::uint32_t* count, XrView* views) {
    const bool quad = info->viewConfigurationType == XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO_WITH_FOVEATED_INSET;
    *count = quad ? 4 : 2;
    if (state) {
        state->viewStateFlags = XR_VIEW_STATE_ORIENTATION_VALID_BIT | XR_VIEW_STATE_POSITION_VALID_BIT |
                                XR_VIEW_STATE_ORIENTATION_TRACKED_BIT | XR_VIEW_STATE_POSITION_TRACKED_BIT;
    }
    if (capacity == 0) return XR_SUCCESS;
    if (capacity < *count) return XR_ERROR_SIZE_INSUFFICIENT;
    bool foveated = false;
    for (auto* chain = static_cast<const XrBaseInStructure*>(info->next); chain; chain = chain->next) {
        if (chain->type == XR_TYPE_VIEW_LOCATE_FOVEATED_RENDERING_VARJO) {
            foveated = reinterpret_cast<const XrViewLocateFoveatedRenderingVARJO*>(chain)->foveatedRenderingActive;
        }
    }
    for (std::uint32_t view = 0; view < *count; ++view) {
        views[view].pose = {{0.0f, 0.0f, 0.0f, 1.0f}, {view % 2 == 0 ? -0.032f : 0.032f, 0.0f, 0.0f}};
        views[view].fov = view < 2 ? kPimaxPeripheryFov : foveated ? kPimaxGazeFocusFov : kPimaxFixedFocusFov;
    }
    if (quad) {
        g_pimax_dcs.focus_for_time.insert_or_assign(info->displayTime, std::make_pair(views[2].fov, views[3].fov));
        ++g_pimax_dcs.quad_locates[info->displayTime];
    }
    return XR_SUCCESS;
}
XrResult XRAPI_PTR PimaxDcsEndFrame(XrSession, const XrFrameEndInfo* info) {
    ++g_pimax_dcs.ends;
    for (std::uint32_t i = 0; i < info->layerCount; ++i) {
        if (info->layers[i]->type != XR_TYPE_COMPOSITION_LAYER_PROJECTION) continue;
        const auto* projection = reinterpret_cast<const XrCompositionLayerProjection*>(info->layers[i]);
        for (std::uint32_t view = 0; view < projection->viewCount && view < 4; ++view) {
            XrFovf fov = projection->views[view].fov;
            const auto stored = g_pimax_dcs.focus_for_time.find(info->displayTime);
            if (view >= 2 && stored != g_pimax_dcs.focus_for_time.end()) {
                fov = view == 2 ? stored->second.first : stored->second.second;
            }
            g_pimax_dcs.shown[view] = fov;
        }
    }
    return XR_SUCCESS;
}

XrResult XRAPI_PTR VarjoEndFrame(XrSession, const XrFrameEndInfo*) {
    ++g_varjo_ends;
    return XR_SUCCESS;
}

// Native Varjo quad views pass through xrEndFrame untouched while Pivot is
// idle and focus sharpening is off. The submitted focus FOV check must still
// count each frame, once, whichever path the frame takes (it sat in the
// projection rewrite only, and read 0/0/0 for such sessions).
void TestVarjoNativeSubmittedFocusCountsEveryFrame() {
    using Peer = depthxr::TurboFrameTestPeer;
    Peer::PrepareVarjoNative(&VarjoLocateViews, &VarjoEndFrame);
    g_varjo_ends = 0;
    std::array<XrCompositionLayerProjectionView, 4> views{};
    for (std::uint32_t view = 0; view < 4; ++view) {
        views[view] = {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW};
        views[view].pose.orientation.w = 1.0f;
        views[view].fov = view < 2 ? XrFovf{-0.9f, 0.9f, 0.9f, -0.9f} : kVarjoFocusFov;
        views[view].subImage.swapchain = reinterpret_cast<XrSwapchain>(static_cast<std::uintptr_t>(0x81 + view));
        views[view].subImage.imageRect = {{0, 0}, {1024, 1024}};
    }
    XrCompositionLayerProjection projection{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    projection.viewCount = 4;
    projection.views = views.data();
    const auto* layer = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&projection);

    // A frame located (unless `located` is false) and submitted for `time`,
    // with its left focus view's left edge at `focus_left`.
    auto frame = [&](XrTime time, bool located, float focus_left) {
        if (located) {
            XrViewLocateInfo locate{XR_TYPE_VIEW_LOCATE_INFO};
            locate.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO_WITH_FOVEATED_INSET;
            locate.displayTime = time;
            XrViewState state{XR_TYPE_VIEW_STATE};
            std::array<XrView, 4> located_views{};
            for (auto& view : located_views) view = {XR_TYPE_VIEW};
            std::uint32_t count = 0;
            const XrResult result =
                Peer::Layer().LocateViews(TestSession(), &locate, &state, 4, &count, located_views.data());
            Expect(result == XR_SUCCESS && count == 4 && located_views[2].fov.angleLeft == kVarjoFocusFov.angleLeft,
                   "A native Varjo locate did not return the runtime's four views");
        }
        views[2].fov.angleLeft = focus_left;
        XrFrameEndInfo info = FrameEndInfo();
        info.displayTime = time;
        info.layerCount = 1;
        info.layers = &layer;
        Expect(Peer::Layer().EndFrame(TestSession(), &info) == XR_SUCCESS, "A native Varjo frame did not end");
    };
    using Counts = std::array<std::uint64_t, 3>;

    frame(30'000'000'000, true, kVarjoFocusFov.angleLeft);
    Expect(Peer::VarjoSubmittedFocus() == Counts{1, 0, 0},
           "A passed-through native Varjo frame's focus views were not checked");
    frame(30'011'111'111, true, kVarjoFocusFov.angleLeft - 0.01f);
    Expect(Peer::VarjoSubmittedFocus() == Counts{2, 1, 0},
           "A passed-through native Varjo frame's other focus FOV was not counted");
    frame(30'022'222'222, false, kVarjoFocusFov.angleLeft);
    Expect(Peer::VarjoSubmittedFocus() == Counts{2, 1, 1},
           "A native Varjo frame for a display time never located was not counted unlocated");
    // Sharpening sends the frame through the projection rewrite: still one check.
    Peer::SharpenVarjoFocus();
    frame(30'033'333'333, true, kVarjoFocusFov.angleLeft);
    Expect(Peer::VarjoSubmittedFocus() == Counts{3, 1, 1},
           "A rewritten native Varjo frame's focus views were not checked exactly once");
    Expect(g_varjo_ends == 4, "Every native Varjo frame must reach the runtime");
    Peer::EndVarjoNative();
}

// --- Varjo's deferred releases with Frame Generation's queue substitution ----------

namespace {

// Direct3D 12 stand-ins with no device behind them, as far as Frame
// Generation's queue substitution uses them: a queue's signals reach their
// fence at once, or, while the test holds the queue (the game's GPU still
// rendering), once it lets the queue run; a queue counts its waits.
template <class Interface>
class FakeD3D12 : public Interface {
  public:
    virtual ~FakeD3D12() = default;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** object) override {
        if (!object) return E_POINTER;
        if (riid != __uuidof(IUnknown) && riid != __uuidof(Interface)) {
            *object = nullptr;
            return E_NOINTERFACE;
        }
        *object = static_cast<Interface*>(this);
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++references_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG left = --references_;
        if (left == 0) delete this;
        return left;
    }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID, UINT*, void*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID, UINT, const void*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID, const IUnknown*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE SetName(LPCWSTR) override { return S_OK; }

  private:
    std::atomic<ULONG> references_{1};
};

template <class T, class... Args>
Microsoft::WRL::ComPtr<T> MakeFake(Args&&... args) {
    Microsoft::WRL::ComPtr<T> object;
    object.Attach(new T(std::forward<Args>(args)...));
    return object;
}

class FakeD3D12Fence final : public FakeD3D12<ID3D12Fence> {
  public:
    FakeD3D12Fence(ID3D12Device* device, UINT64 value) : device_(device), value_(value) {}
    HRESULT STDMETHODCALLTYPE GetDevice(REFIID riid, void** device) override {
        return device_->QueryInterface(riid, device);
    }
    UINT64 STDMETHODCALLTYPE GetCompletedValue() override {
        std::scoped_lock lock(mutex_);
        return value_;
    }
    HRESULT STDMETHODCALLTYPE SetEventOnCompletion(UINT64 value, HANDLE event) override {
        std::scoped_lock lock(mutex_);
        if (value <= value_) {
            SetEvent(event);
        } else {
            waiters_.emplace_back(value, event);
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Signal(UINT64 value) override {
        std::scoped_lock lock(mutex_);
        value_ = value;
        for (auto it = waiters_.begin(); it != waiters_.end();) {
            if (it->first <= value_) {
                SetEvent(it->second);
                it = waiters_.erase(it);
            } else {
                ++it;
            }
        }
        return S_OK;
    }

  private:
    ID3D12Device* device_;
    std::mutex mutex_;
    UINT64 value_;
    std::vector<std::pair<UINT64, HANDLE>> waiters_;
};

class FakeD3D12Queue final : public FakeD3D12<ID3D12CommandQueue> {
  public:
    FakeD3D12Queue(ID3D12Device* device, const D3D12_COMMAND_QUEUE_DESC& desc) : device_(device), desc_(desc) {}
    // The work queued from now on runs only at Run.
    void Hold() { held_ = true; }
    void Run() {
        held_ = false;
        for (const auto& [fence, value] : pending_) fence->Signal(value);
        pending_.clear();
    }
    std::uint64_t Waits() const { return waits_; }

    HRESULT STDMETHODCALLTYPE GetDevice(REFIID riid, void** device) override {
        return device_->QueryInterface(riid, device);
    }
    void STDMETHODCALLTYPE UpdateTileMappings(ID3D12Resource*, UINT, const D3D12_TILED_RESOURCE_COORDINATE*,
                                              const D3D12_TILE_REGION_SIZE*, ID3D12Heap*, UINT,
                                              const D3D12_TILE_RANGE_FLAGS*, const UINT*, const UINT*,
                                              D3D12_TILE_MAPPING_FLAGS) override {}
    void STDMETHODCALLTYPE CopyTileMappings(ID3D12Resource*, const D3D12_TILED_RESOURCE_COORDINATE*, ID3D12Resource*,
                                            const D3D12_TILED_RESOURCE_COORDINATE*, const D3D12_TILE_REGION_SIZE*,
                                            D3D12_TILE_MAPPING_FLAGS) override {}
    void STDMETHODCALLTYPE ExecuteCommandLists(UINT, ID3D12CommandList* const*) override {}
    void STDMETHODCALLTYPE SetMarker(UINT, const void*, UINT) override {}
    void STDMETHODCALLTYPE BeginEvent(UINT, const void*, UINT) override {}
    void STDMETHODCALLTYPE EndEvent() override {}
    HRESULT STDMETHODCALLTYPE Signal(ID3D12Fence* fence, UINT64 value) override {
        if (held_) {
            pending_.emplace_back(fence, value);
        } else {
            fence->Signal(value);
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Wait(ID3D12Fence*, UINT64) override {
        ++waits_;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetTimestampFrequency(UINT64* frequency) override {
        *frequency = 1;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetClockCalibration(UINT64* gpu, UINT64* cpu) override {
        *gpu = *cpu = 0;
        return S_OK;
    }
    D3D12_COMMAND_QUEUE_DESC STDMETHODCALLTYPE GetDesc() override { return desc_; }

  private:
    ID3D12Device* device_;
    D3D12_COMMAND_QUEUE_DESC desc_;
    bool held_{false};
    std::vector<std::pair<Microsoft::WRL::ComPtr<ID3D12Fence>, UINT64>> pending_;
    std::uint64_t waits_{0};
};

class FakeD3D12Device final : public FakeD3D12<ID3D12Device> {
  public:
    // The queue created on it last (the runtime's, once a session is prepared).
    FakeD3D12Queue* LastQueue() const { return last_queue_; }

    HRESULT STDMETHODCALLTYPE CreateCommandQueue(const D3D12_COMMAND_QUEUE_DESC* desc, REFIID riid,
                                                 void** queue) override {
        last_queue_ = new FakeD3D12Queue(this, *desc);
        const HRESULT result = last_queue_->QueryInterface(riid, queue);
        last_queue_->Release();
        return result;
    }
    HRESULT STDMETHODCALLTYPE CreateFence(UINT64 value, D3D12_FENCE_FLAGS, REFIID riid, void** fence) override {
        auto* created = new FakeD3D12Fence(this, value);
        const HRESULT result = created->QueryInterface(riid, fence);
        created->Release();
        return result;
    }
    // Nothing else is used.
    UINT STDMETHODCALLTYPE GetNodeCount() override { return 1; }
    HRESULT STDMETHODCALLTYPE CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE, REFIID, void** out) override {
        return None(out);
    }
    HRESULT STDMETHODCALLTYPE CreateGraphicsPipelineState(const D3D12_GRAPHICS_PIPELINE_STATE_DESC*, REFIID,
                                                          void** out) override {
        return None(out);
    }
    HRESULT STDMETHODCALLTYPE CreateComputePipelineState(const D3D12_COMPUTE_PIPELINE_STATE_DESC*, REFIID,
                                                         void** out) override {
        return None(out);
    }
    HRESULT STDMETHODCALLTYPE CreateCommandList(UINT, D3D12_COMMAND_LIST_TYPE, ID3D12CommandAllocator*,
                                                ID3D12PipelineState*, REFIID, void** out) override {
        return None(out);
    }
    HRESULT STDMETHODCALLTYPE CheckFeatureSupport(D3D12_FEATURE, void*, UINT) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CreateDescriptorHeap(const D3D12_DESCRIPTOR_HEAP_DESC*, REFIID, void** out) override {
        return None(out);
    }
    UINT STDMETHODCALLTYPE GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE) override { return 0; }
    HRESULT STDMETHODCALLTYPE CreateRootSignature(UINT, const void*, SIZE_T, REFIID, void** out) override {
        return None(out);
    }
    void STDMETHODCALLTYPE CreateConstantBufferView(const D3D12_CONSTANT_BUFFER_VIEW_DESC*,
                                                    D3D12_CPU_DESCRIPTOR_HANDLE) override {}
    void STDMETHODCALLTYPE CreateShaderResourceView(ID3D12Resource*, const D3D12_SHADER_RESOURCE_VIEW_DESC*,
                                                    D3D12_CPU_DESCRIPTOR_HANDLE) override {}
    void STDMETHODCALLTYPE CreateUnorderedAccessView(ID3D12Resource*, ID3D12Resource*,
                                                     const D3D12_UNORDERED_ACCESS_VIEW_DESC*,
                                                     D3D12_CPU_DESCRIPTOR_HANDLE) override {}
    void STDMETHODCALLTYPE CreateRenderTargetView(ID3D12Resource*, const D3D12_RENDER_TARGET_VIEW_DESC*,
                                                  D3D12_CPU_DESCRIPTOR_HANDLE) override {}
    void STDMETHODCALLTYPE CreateDepthStencilView(ID3D12Resource*, const D3D12_DEPTH_STENCIL_VIEW_DESC*,
                                                  D3D12_CPU_DESCRIPTOR_HANDLE) override {}
    void STDMETHODCALLTYPE CreateSampler(const D3D12_SAMPLER_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE) override {}
    void STDMETHODCALLTYPE CopyDescriptors(UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, const UINT*, UINT,
                                           const D3D12_CPU_DESCRIPTOR_HANDLE*, const UINT*,
                                           D3D12_DESCRIPTOR_HEAP_TYPE) override {}
    void STDMETHODCALLTYPE CopyDescriptorsSimple(UINT, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE,
                                                 D3D12_DESCRIPTOR_HEAP_TYPE) override {}
    D3D12_RESOURCE_ALLOCATION_INFO STDMETHODCALLTYPE GetResourceAllocationInfo(UINT, UINT,
                                                                               const D3D12_RESOURCE_DESC*) override {
        return {};
    }
    D3D12_HEAP_PROPERTIES STDMETHODCALLTYPE GetCustomHeapProperties(UINT, D3D12_HEAP_TYPE) override { return {}; }
    HRESULT STDMETHODCALLTYPE CreateCommittedResource(const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS,
                                                      const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES,
                                                      const D3D12_CLEAR_VALUE*, REFIID, void** out) override {
        return None(out);
    }
    HRESULT STDMETHODCALLTYPE CreateHeap(const D3D12_HEAP_DESC*, REFIID, void** out) override { return None(out); }
    HRESULT STDMETHODCALLTYPE CreatePlacedResource(ID3D12Heap*, UINT64, const D3D12_RESOURCE_DESC*,
                                                   D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID,
                                                   void** out) override {
        return None(out);
    }
    HRESULT STDMETHODCALLTYPE CreateReservedResource(const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES,
                                                     const D3D12_CLEAR_VALUE*, REFIID, void** out) override {
        return None(out);
    }
    HRESULT STDMETHODCALLTYPE CreateSharedHandle(ID3D12DeviceChild*, const SECURITY_ATTRIBUTES*, DWORD, LPCWSTR,
                                                 HANDLE* handle) override {
        if (handle) *handle = nullptr;
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE OpenSharedHandle(HANDLE, REFIID, void** out) override { return None(out); }
    HRESULT STDMETHODCALLTYPE OpenSharedHandleByName(LPCWSTR, DWORD, HANDLE* handle) override {
        if (handle) *handle = nullptr;
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE MakeResident(UINT, ID3D12Pageable* const*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE Evict(UINT, ID3D12Pageable* const*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE GetDeviceRemovedReason() override { return S_OK; }
    void STDMETHODCALLTYPE GetCopyableFootprints(const D3D12_RESOURCE_DESC*, UINT, UINT, UINT64,
                                                 D3D12_PLACED_SUBRESOURCE_FOOTPRINT*, UINT*, UINT64*,
                                                 UINT64*) override {}
    HRESULT STDMETHODCALLTYPE CreateQueryHeap(const D3D12_QUERY_HEAP_DESC*, REFIID, void** out) override {
        return None(out);
    }
    HRESULT STDMETHODCALLTYPE SetStablePowerState(BOOL) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE CreateCommandSignature(const D3D12_COMMAND_SIGNATURE_DESC*, ID3D12RootSignature*,
                                                     REFIID, void** out) override {
        return None(out);
    }
    void STDMETHODCALLTYPE GetResourceTiling(ID3D12Resource*, UINT*, D3D12_PACKED_MIP_INFO*, D3D12_TILE_SHAPE*,
                                             UINT*, UINT, D3D12_SUBRESOURCE_TILING*) override {}
    LUID STDMETHODCALLTYPE GetAdapterLuid() override { return {}; }

  private:
    static HRESULT None(void** out) {
        if (out) *out = nullptr;
        return E_NOTIMPL;
    }
    FakeD3D12Queue* last_queue_{nullptr};
};

// The runtime's calls on one swapchain, held to OpenXR's order as strictly as
// runtimes may: an image is acquired only while the application holds fewer
// than all of them, waited for only when none is waited for and not yet
// released, and released only once waited for.
struct VarjoSwapchainRuntime {
    std::uint32_t images{3};
    std::uint32_t acquired{0};
    std::uint32_t next{0};
    bool waited{false};
    // a(cquire), w(ait), r(elease) and the frames' e(nd), as the runtime saw them
    std::string calls;
    int refused{0};
};
VarjoSwapchainRuntime g_varjo_swapchain;

XrResult XRAPI_PTR VarjoSwapchainEndFrame(XrSession, const XrFrameEndInfo*) {
    g_varjo_swapchain.calls += 'e';
    return XR_SUCCESS;
}

XrResult XRAPI_PTR VarjoAcquire(XrSwapchain, const XrSwapchainImageAcquireInfo*, std::uint32_t* index) {
    auto& runtime = g_varjo_swapchain;
    if (runtime.acquired == runtime.images) {
        ++runtime.refused;
        return XR_ERROR_CALL_ORDER_INVALID;
    }
    ++runtime.acquired;
    if (index) *index = runtime.next;
    runtime.next = (runtime.next + 1) % runtime.images;
    runtime.calls += 'a';
    return XR_SUCCESS;
}
XrResult XRAPI_PTR VarjoWait(XrSwapchain, const XrSwapchainImageWaitInfo*) {
    auto& runtime = g_varjo_swapchain;
    if (runtime.waited || runtime.acquired == 0) {
        ++runtime.refused;
        return XR_ERROR_CALL_ORDER_INVALID;
    }
    runtime.waited = true;
    runtime.calls += 'w';
    return XR_SUCCESS;
}
XrResult XRAPI_PTR VarjoRelease(XrSwapchain, const XrSwapchainImageReleaseInfo*) {
    auto& runtime = g_varjo_swapchain;
    if (!runtime.waited) {
        ++runtime.refused;
        return XR_ERROR_CALL_ORDER_INVALID;
    }
    runtime.waited = false;
    --runtime.acquired;
    runtime.calls += 'r';
    return XR_SUCCESS;
}

} // namespace

// On Varjo the releases of a quad views session's swapchains reach the runtime
// only at the game's xrEndFrame. There they go as the game's own releases go
// with Frame Generation's queue substitution: a layer Frame Generation shows
// but does not capture (OpenKneeboard's kneeboard) is released once the game's
// GPU work on it has run, and the runtime's queue, on which Frame Generation
// writes its frames, never waits for the game's frame. 0.19.1 queued that wait
// for every deferred release (issue #96: in Dynamic on a Varjo Aero, the
// presenter's xrEndFrame waited for the game's GPU frame before nearly every
// missed refresh).
void TestVarjoDeferredReleasesKeepFrameGenUnblocked() {
    using Peer = depthxr::TurboFrameTestPeer;
    Peer::PrepareVarjoNative(&VarjoLocateViews, &VarjoSwapchainEndFrame);
    g_varjo_swapchain = {};
    const auto device = MakeFake<FakeD3D12Device>();
    const auto game = MakeFake<FakeD3D12Queue>(
        device.Get(), D3D12_COMMAND_QUEUE_DESC{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0});
    XrGraphicsBindingD3D12KHR binding{XR_TYPE_GRAPHICS_BINDING_D3D12_KHR};
    binding.device = device.Get();
    binding.queue = game.Get();
    XrSessionCreateInfo create{XR_TYPE_SESSION_CREATE_INFO};
    create.next = &binding;
    const XrSwapchain kneeboard = reinterpret_cast<XrSwapchain>(static_cast<std::uintptr_t>(0x95));
    Expect(Peer::DeferVarjoReleases(TestSession(), kneeboard, g_varjo_swapchain.images, &create,
                                    {&VarjoAcquire, &VarjoWait, &VarjoRelease}),
           "Varjo deferred releases: the session did not get Frame Generation's queue with shown layers lazy");
    FakeD3D12Queue* runtime_queue = device->LastQueue();
    auto& layer = Peer::Layer();
    const std::string& calls = g_varjo_swapchain.calls;

    // The game's frame: its projection's four views (the kneeboard is shown
    // in Frame Generation's frames, ShowLayerLazily).
    std::array<XrCompositionLayerProjectionView, 4> views{};
    for (std::uint32_t view = 0; view < 4; ++view) {
        views[view] = {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW};
        views[view].pose.orientation.w = 1.0f;
        views[view].fov = view < 2 ? XrFovf{-0.9f, 0.9f, 0.9f, -0.9f} : kVarjoFocusFov;
        views[view].subImage.swapchain = reinterpret_cast<XrSwapchain>(static_cast<std::uintptr_t>(0x81 + view));
        views[view].subImage.imageRect = {{0, 0}, {1024, 1024}};
    }
    XrCompositionLayerProjection projection{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    projection.viewCount = 4;
    projection.views = views.data();
    const auto* projection_layer = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&projection);
    XrCompositionLayerQuad quad{XR_TYPE_COMPOSITION_LAYER_QUAD};
    quad.pose.orientation.w = 1.0f;
    quad.subImage.swapchain = kneeboard;
    quad.subImage.imageRect = {{0, 0}, {512, 512}};
    quad.size = {0.3f, 0.3f};
    const std::array<const XrCompositionLayerBaseHeader*, 2> shown_layers{
        projection_layer, reinterpret_cast<const XrCompositionLayerBaseHeader*>(&quad)};
    XrTime time = 40'000'000'000;
    auto end = [&](std::uint32_t layer_count, const std::string& what) {
        XrFrameEndInfo info = FrameEndInfo();
        info.displayTime = (time += 11'111'111);
        info.layerCount = layer_count;
        info.layers = shown_layers.data();
        Expect(layer.EndFrame(TestSession(), &info) == XR_SUCCESS,
               "Varjo deferred releases: " + what + ": the frame did not end");
    };
    // The kneeboard drawn (its GPU work queued) and released, then the frame
    // ended.
    auto frame = [&](const std::string& what) {
        std::uint32_t index = 0;
        const XrSwapchainImageWaitInfo wait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO, nullptr, XR_INFINITE_DURATION};
        const XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        Expect(layer.AcquireSwapchainImage(kneeboard, nullptr, &index) == XR_SUCCESS &&
                   layer.WaitSwapchainImage(kneeboard, &wait) == XR_SUCCESS,
               "Varjo deferred releases: " + what + ": the kneeboard's image was not handed out (" + calls + ")");
        const std::size_t before = calls.size();
        Expect(layer.ReleaseSwapchainImage(kneeboard, &release) == XR_SUCCESS && calls.size() == before,
               "Varjo deferred releases: " + what + ": the release was not deferred until xrEndFrame (" + calls + ")");
        end(1, what);
    };
    auto waits = [&] { return std::to_string(runtime_queue->Waits()) + " runtime queue waits"; };

    // Before a frame of Frame Generation's showed the kneeboard lazily, its
    // release goes at xrEndFrame with the runtime's queue waiting for the
    // game's work on it.
    game->Hold();
    frame("first frame");
    Expect(calls == "awre" && runtime_queue->Waits() == 1,
           "Varjo deferred releases: a release before the layer was shown lazily did not go at xrEndFrame after the "
           "game's work (" + calls + ", " + waits() + ")");
    game->Run();
    Peer::ShowLayerLazily(kneeboard);

    // Shown lazily: a deferred release whose work has not run is held back
    // at xrEndFrame, and the runtime's queue does not wait for the game.
    game->Hold();
    frame("second frame");
    Expect(calls == "awreawe" && runtime_queue->Waits() == 1,
           "Varjo deferred releases: a deferred release of a layer shown lazily made the runtime's queue wait for "
           "the game's frame (" + calls + ", " + waits() + ")");
    Peer::ShowLayerLazily(kneeboard);
    Expect(calls == "awreawe", "Varjo deferred releases: a frame showing the layer got a release whose work has not run");
    // Its work runs: the release reaches the runtime at the game's next call
    // on the swapchain, before it; the next one, done by xrEndFrame, goes there.
    game->Run();
    frame("third frame");
    Expect(calls == "awreawerawre" && runtime_queue->Waits() == 1,
           "Varjo deferred releases: releases whose work has run did not reach the runtime unwaited (" + calls + ", " +
               waits() + ")");

    // A frame passing through (Frame Generation not showing its own images)
    // that shows the kneeboard: the release held back goes first, the
    // runtime's queue waiting for its work, before the frame reaches the runtime.
    game->Hold();
    frame("fourth frame");
    end(2, "a frame passing through");
    Expect(calls == "awreawerawreawere" && runtime_queue->Waits() == 2,
           "Varjo deferred releases: a frame passing through reached the runtime before the release it shows (" +
               calls + ", " + waits() + ")");
    game->Run();
    const auto shown = Peer::ShownLayers();
    Expect(shown.releases == 3 && shown.cpu_waits == 0 && shown.gpu_waits == 0 && g_varjo_swapchain.refused == 0,
           "Varjo deferred releases: the shown-layer counts are off (" + std::to_string(shown.releases) + " lazy, " +
               std::to_string(shown.cpu_waits) + " CPU waits, " + std::to_string(shown.gpu_waits) +
               " queue waits, " + std::to_string(g_varjo_swapchain.refused) + " calls refused)");
    Peer::EndVarjoReleases(kneeboard);
    Peer::EndVarjoNative();
}

namespace {

// What the runtime's xrCreateSession was given: the queue named in its
// Direct3D 12 binding and that queue's priority, and whether the session's
// shown layers were lazy.
ID3D12CommandQueue* g_created_queue = nullptr;
INT g_created_priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
bool g_created_shown_lazy = false;
bool g_created_queue_diagnostics = false;

// Records what it was given and refuses the session (the layer then lets
// the queue substitution go).
XrResult XRAPI_PTR RefusingCreateSession(XrInstance, const XrSessionCreateInfo* info, XrSession*) {
    const auto* binding = static_cast<const XrGraphicsBindingD3D12KHR*>(info->next);
    if (binding->type == XR_TYPE_GRAPHICS_BINDING_D3D12_KHR && binding->queue) {
        g_created_queue = binding->queue;
        g_created_priority = binding->queue->GetDesc().Priority;
    }
    g_created_shown_lazy = depthxr::TurboFrameTestPeer::ShownLayersLazy();
    g_created_queue_diagnostics = depthxr::TurboFrameTestPeer::QueueDiagnosticsEnabled();
    return XR_ERROR_RUNTIME_FAILURE;
}

} // namespace

// A Direct3D 12 game with Frame Generation on: the runtime gets a queue of
// Frame Generation's own, and the layers it shows but Frame Generation does
// not capture are kept lazy (OpenKneeboard's kneeboard in MSFS or DCS), not
// only in Vulkan games as in 0.19.1; VECTORXR_FRAMEGEN_SHOWN_LAYERS=off keeps
// them as they were.
void TestFrameGenSessionKeepsShownLayersLazy() {
    using Peer = depthxr::TurboFrameTestPeer;
    const auto device = MakeFake<FakeD3D12Device>();
    const auto game = MakeFake<FakeD3D12Queue>(
        device.Get(), D3D12_COMMAND_QUEUE_DESC{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0});
    XrGraphicsBindingD3D12KHR binding{XR_TYPE_GRAPHICS_BINDING_D3D12_KHR};
    binding.device = device.Get();
    binding.queue = game.Get();
    XrSessionCreateInfo create{XR_TYPE_SESSION_CREATE_INFO};
    create.next = &binding;
    for (const char* setting : {"", "off"}) {
        _putenv_s("VECTORXR_FRAMEGEN_SHOWN_LAYERS", setting);
        const bool diagnostic = *setting == '\0';
        _putenv_s("VECTORXR_FRAMEGEN_QUEUE_DIAGNOSTICS", diagnostic ? "1" : "");
        g_created_queue = nullptr;
        g_created_priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
        g_created_shown_lazy = false;
        const XrResult result = Peer::CreateFrameGenSession(&create, &RefusingCreateSession);
        const bool lazy = *setting == '\0';
        Expect(result == XR_ERROR_RUNTIME_FAILURE && g_created_queue && g_created_queue != game.Get() &&
                   g_created_priority == D3D12_COMMAND_QUEUE_PRIORITY_HIGH && g_created_shown_lazy == lazy,
               std::string("A Direct3D 12 Frame Generation session ") +
                   (lazy ? "did not keep shown layers lazy by default"
                         : "kept shown layers lazy with VECTORXR_FRAMEGEN_SHOWN_LAYERS=off") +
                   (g_created_queue == game.Get() ? " (the runtime got the game's queue)" : ""));
        Expect(!Peer::ShownLayersLazy(), "A refused session's queue substitution was kept");
        Expect(g_created_queue_diagnostics == diagnostic,
               "The queue diagnostics opt-in was not read at session creation");
    }
    _putenv_s("VECTORXR_FRAMEGEN_SHOWN_LAYERS", "");
    _putenv_s("VECTORXR_FRAMEGEN_QUEUE_DIAGNOSTICS", "");
}

std::chrono::milliseconds g_slow_queue_end_delay{0};
XrResult g_slow_queue_end_result = XR_SUCCESS;
int g_slow_queue_end_calls = 0;
XrResult XRAPI_PTR SlowQueueEndFrame(XrSession, const XrFrameEndInfo*) {
    ++g_slow_queue_end_calls;
    std::this_thread::sleep_for(g_slow_queue_end_delay);
    return g_slow_queue_end_result;
}

// The real SubmitRuntimeFrame hook, with the same stand-in D3D12 queue as
// the deferred-release tests. No slow-call snapshots are taken on the fast
// or disabled path; slow calls preserve their result and are rate limited.
void TestQueueSlowRuntimeDiagnosticsAreOptInAndBounded() {
    using Peer = depthxr::TurboFrameTestPeer;
    Peer::PrepareVarjoNative(&VarjoLocateViews, &SlowQueueEndFrame);
    g_varjo_swapchain = {};
    const auto device = MakeFake<FakeD3D12Device>();
    const auto game = MakeFake<FakeD3D12Queue>(
        device.Get(), D3D12_COMMAND_QUEUE_DESC{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0});
    XrGraphicsBindingD3D12KHR binding{XR_TYPE_GRAPHICS_BINDING_D3D12_KHR};
    binding.device = device.Get();
    binding.queue = game.Get();
    XrSessionCreateInfo create{XR_TYPE_SESSION_CREATE_INFO};
    create.next = &binding;
    const auto swapchain = reinterpret_cast<XrSwapchain>(static_cast<std::uintptr_t>(149));
    const depthxr::FrameGenQueueSubstitution::Calls calls{&VarjoAcquire, &VarjoWait, &VarjoRelease};
    Expect(Peer::DeferVarjoReleases(TestSession(), swapchain, 3, &create, calls),
           "Slow-call diagnostic test could not prepare queue substitution");
    // A real queue entry makes the submitted ID directly comparable with
    // the per-swapchain progress snapshot, including decimal formatting.
    std::uint32_t index = 0;
    const XrSwapchainImageWaitInfo wait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO, nullptr, XR_INFINITE_DURATION};
    const XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    Expect(Peer::Queue().Acquire(swapchain, 3, calls, nullptr, &index) == XR_SUCCESS &&
               Peer::Queue().Wait(swapchain, false, calls, &wait) == XR_SUCCESS &&
               Peer::Queue().Release(swapchain, false, calls, &release) == XR_SUCCESS,
           "Slow-call diagnostic test could not seed swapchain queue state");
    std::array<XrCompositionLayerProjectionView, 2> views{{{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW},
                                                        {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}}};
    views[0].subImage.swapchain = swapchain;
    views[1].subImage.swapchain = reinterpret_cast<XrSwapchain>(static_cast<std::uintptr_t>(150));
    XrCompositionLayerProjection projection{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    projection.viewCount = 2;
    projection.views = views.data();
    XrCompositionLayerQuad quad{XR_TYPE_COMPOSITION_LAYER_QUAD};
    quad.subImage.swapchain = swapchain; // ID already named by the projection
    const std::array<const XrCompositionLayerBaseHeader*, 2> layers{
        reinterpret_cast<const XrCompositionLayerBaseHeader*>(&projection),
        reinterpret_cast<const XrCompositionLayerBaseHeader*>(&quad)};
    auto info = FrameEndInfo();
    info.layerCount = 2;
    info.layers = layers.data();
    const std::string marker = "Frame Generation slow runtime xrEndFrame:";
    const std::size_t log_start = Peer::Log().size();
    g_slow_queue_end_calls = 0;
    g_slow_queue_end_result = XR_ERROR_TIME_INVALID;
    g_slow_queue_end_delay = 275ms;
    Peer::ConfigureQueueDiagnostics(false);
    Expect(Peer::SubmitRuntimeFrame(&info) == XR_ERROR_TIME_INVALID,
           "Disabled queue diagnostics changed the runtime result");
    Expect(Peer::Log().substr(log_start).find(marker) == std::string::npos,
           "A disabled slow-call diagnostic emitted a snapshot");
    Peer::ConfigureQueueDiagnostics(true);
    g_slow_queue_end_delay = 0ms;
    Expect(Peer::SubmitRuntimeFrame(&info) == XR_ERROR_TIME_INVALID &&
               Peer::Log().substr(log_start).find(marker) == std::string::npos,
           "A fast runtime call emitted a slow-call snapshot or changed its result");
    g_slow_queue_end_delay = 275ms;
    Expect(Peer::SubmitRuntimeFrame(&info) == XR_ERROR_TIME_INVALID &&
               Peer::SubmitRuntimeFrame(&info) == XR_ERROR_TIME_INVALID,
           "Opt-in queue diagnostics changed the runtime failure result");
    std::string log = Peer::Log().substr(log_start);
    const auto first = log.find(marker);
    Expect(first != std::string::npos && log.find(marker, first + marker.size()) == std::string::npos &&
               log.find("submittedSwapchains=[149,150]") != std::string::npos &&
               log.find("swapchain=149") != std::string::npos && log.find("result=-30") != std::string::npos,
           "Slow-call snapshots were not rate limited or lost the correlated submitted IDs/result");
    Peer::ConfigureQueueDiagnostics(true); // let the next diagnostic interval become eligible
    Expect(Peer::SubmitRuntimeFrame(&info) == XR_ERROR_TIME_INVALID,
           "A later slow-call snapshot changed the runtime result");
    log = Peer::Log().substr(log_start);
    Expect(log.find(marker, log.find(marker) + marker.size()) != std::string::npos && g_slow_queue_end_calls == 5,
           "A later diagnostic interval stayed silent, or a failed EndFrame was retried");
    Peer::ConfigureQueueDiagnostics(false);
    Peer::EndVarjoReleases(swapchain);
    Peer::EndVarjoNative();
}

// Frames whose quad views Frame Generation claims (four views, given to it)
// and frames forwarded as composed (two views) alternate when Frame
// Generation's capture misses: that is not a topology change each time, and
// must not spend the session's twelve topology lines.
void TestTopologyFollowsFrameGenClaimsApart() {
    using Peer = depthxr::TurboFrameTestPeer;
    Peer::ResetTopology();
    std::array<XrCompositionLayerProjectionView, 4> views{};
    for (auto& view : views) {
        view = {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW};
        view.pose.orientation.w = 1.0f;
    }
    XrCompositionLayerProjection quad{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    quad.viewCount = 4;
    quad.views = views.data();
    XrCompositionLayerProjection stereo = quad;
    stereo.viewCount = 2;
    const auto* quad_layer = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&quad);
    const auto* stereo_layer = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&stereo);
    XrFrameEndInfo quad_frame = FrameEndInfo();
    quad_frame.layerCount = 1;
    quad_frame.layers = &quad_layer;
    XrFrameEndInfo stereo_frame = quad_frame;
    stereo_frame.layers = &stereo_layer;
    int budget = 12;
    for (int flip = 0; flip < 8; ++flip) {
        budget = Peer::ObserveTopology(&quad_frame, true);
        budget = Peer::ObserveTopology(&stereo_frame, false);
    }
    Expect(budget == 10, "Frames moving between Frame Generation's claim and forwarding spent the topology budget");
    Expect(Peer::ObserveTopology(&quad_frame, false) == 9,
           "A forwarded frame's own topology change was not logged");
    Peer::ResetTopology();
}

// Star Citizen submits a projection and a HUD quad layer. The topology line
// names each layer's space by kind (never the handle), and a quad's size,
// pose and eye: a VIEW-space HUD moves with the head, a LOCAL one steps at the
// game's rate. A quad moving between spaces is a topology change; its pose or
// size changing is not (it would spend the budget every frame).
void TestTopologyNamesLayerSpaces() {
    using Peer = depthxr::TurboFrameTestPeer;
    const auto directory = std::filesystem::temp_directory_path() /
                           ("vxr-topology-spaces-" + std::to_string(GetCurrentProcessId()));
    std::error_code error;
    std::filesystem::remove_all(directory, error);
    std::filesystem::create_directories(directory);
    Peer::StartLog(directory / "topology.log");
    Peer::ResetTopology();
    const XrSpace view = reinterpret_cast<XrSpace>(0x5101), local = reinterpret_cast<XrSpace>(0x5102);
    Peer::TrackSpaces(view, local);

    std::array<XrCompositionLayerProjectionView, 2> views{};
    for (auto& eye : views) {
        eye = {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW};
        eye.pose.orientation.w = 1.0f;
    }
    XrCompositionLayerProjection projection{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    projection.space = local;
    projection.viewCount = 2;
    projection.views = views.data();
    XrCompositionLayerQuad quad{XR_TYPE_COMPOSITION_LAYER_QUAD};
    quad.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    quad.space = view;
    quad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    quad.size = {1.6f, 0.9f};
    quad.pose.position = {0.0f, -0.1f, -1.5f};
    quad.pose.orientation.w = 1.0f;
    const std::array<const XrCompositionLayerBaseHeader*, 2> layers{
        reinterpret_cast<const XrCompositionLayerBaseHeader*>(&projection),
        reinterpret_cast<const XrCompositionLayerBaseHeader*>(&quad)};
    XrFrameEndInfo frame = FrameEndInfo();
    frame.layerCount = 2;
    frame.layers = layers.data();
    const std::string prefix = "Composition layer topology forwarded downstream by VectorXR: ";

    Expect(Peer::ObserveTopology(&frame, false) == 11, "The first frame's topology was not logged");
    std::string text = Peer::Log();
    Expect(text.find(prefix + "layerCount=2, blendMode=1, layers=[0:projection(type=35,flags=0x0,views=2,space=LOCAL), "
                              "1:quad(type=36,flags=0x2,space=VIEW,size=1.60x0.90,"
                              "pose=(0.000,-0.100,-1.500|0.000,0.000,0.000,1.000),eye=0)].") != std::string::npos,
           "The topology line did not name the layers' spaces and the quad's size, pose and eye");

    // The HUD moves and resizes: the same topology.
    quad.size = {2.0f, 1.125f};
    quad.pose.position = {0.2f, 0.0f, -1.2f};
    quad.pose.orientation = {0.0f, 0.0871557f, 0.0f, 0.9961947f};
    Expect(Peer::ObserveTopology(&frame, false) == 11, "A quad's new pose or size spent the topology budget");
    Expect(Occurrences(Peer::Log(), prefix) == 1, "A quad's new pose or size was logged as a topology change");

    // The HUD moves to LOCAL space: a change, logged once.
    quad.space = local;
    quad.pose.position = {-0.0004f, 1.1f, -1.2f};
    Expect(Peer::ObserveTopology(&frame, false) == 10, "A quad moving to LOCAL space was not one topology change");
    Expect(Peer::ObserveTopology(&frame, false) == 10, "An unchanged frame spent the topology budget");
    text = Peer::Log();
    Expect(Occurrences(text, prefix) == 2 &&
               text.find("1:quad(type=36,flags=0x2,space=LOCAL,size=2.00x1.13,"
                         "pose=(0.000,1.100,-1.200|0.000,0.087,0.000,0.996),eye=0)].") != std::string::npos,
           "A quad moving to LOCAL space was not logged with its new space");

    Peer::ForgetSpaces(view, local);
    Peer::ResetTopology();
    Peer::ReleaseLog(directory / "released.log");
    std::filesystem::remove_all(directory, error);
}

XrResult XRAPI_CALL LocatedSpace(XrSpace, XrSpace, XrTime, XrSpaceLocation* location) {
    location->locationFlags = XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT;
    location->pose.orientation.w = 1.0f;
    return XR_SUCCESS;
}

// Star Citizen's images turn less far than the head poses it submits. The
// flight recorder's `locspace` row tells when the game locates VIEW space
// (its camera), against its xrLocateViews (`locate`): once per time, with
// both spaces' kinds, and never for locates of other spaces.
void TestRecorderRecordsViewSpaceLocates() {
    using Peer = depthxr::TurboFrameTestPeer;
    const auto directory = std::filesystem::temp_directory_path() /
                           ("vxr-locspace-" + std::to_string(GetCurrentProcessId()));
    std::error_code error;
    std::filesystem::remove_all(directory, error);
    const auto log = Peer::StartRecorder(directory / "frame.log");
    const XrSpace view = reinterpret_cast<XrSpace>(0x5201), local = reinterpret_cast<XrSpace>(0x5202);
    const XrSpace action = reinterpret_cast<XrSpace>(0x5203);
    Peer::TrackSpaces(view, local);
    constexpr XrTime kFrame = 30'000'000'000, kNext = 30'011'111'111, kLater = 30'022'222'222;
    // VIEW in LOCAL, then again and the other way round at the same time
    // (DCS locates VIEW space several times a frame): one row.
    Expect(Peer::LocateSpace(view, local, kFrame, &LocatedSpace) == XR_SUCCESS &&
               Peer::LocateSpace(view, local, kFrame, &LocatedSpace) == XR_SUCCESS &&
               Peer::LocateSpace(local, view, kFrame, &LocatedSpace) == XR_SUCCESS,
           "A VIEW-space locate failed");
    // An action space in LOCAL: no row.
    Expect(Peer::LocateSpace(action, local, kNext, &LocatedSpace) == XR_SUCCESS, "An action-space locate failed");
    // LOCAL in VIEW at a new time: a row.
    Expect(Peer::LocateSpace(local, view, kLater, &LocatedSpace) == XR_SUCCESS, "A later VIEW-space locate failed");
    Peer::EndRecorder();
    std::string recording;
    for (unsigned part = 0; part < 2; ++part) {
        std::ifstream stream(depthxr::TurboTimingTrace::RecorderPath(log, part));
        recording.append(std::istreambuf_iterator<char>(stream), {});
    }
    Expect(Occurrences(recording, " event=locspace ") == 2,
           "The recorder did not hold one locspace row per VIEW-space locate time");
    Expect(recording.find(" event=locspace a=" + std::to_string(kFrame) + " b=1 c=2 ") != std::string::npos,
           "VIEW located in LOCAL was not recorded with its time and kinds (1 VIEW, 2 LOCAL)");
    Expect(recording.find(" event=locspace a=" + std::to_string(kLater) + " b=2 c=1 ") != std::string::npos,
           "LOCAL located in VIEW was not recorded with its time and kinds");
    Expect(recording.find(" event=locspace a=" + std::to_string(kNext) + " ") == std::string::npos,
           "An action space's locate was recorded as a VIEW-space locate");
    Peer::ForgetSpaces(view, local);
    Peer::ReleaseLog(directory / "released.log");
    std::filesystem::remove_all(directory, error);
}

XrResult XRAPI_CALL LocatedStereoViews(XrSession, const XrViewLocateInfo*, XrViewState* state, std::uint32_t capacity,
                                       std::uint32_t* count, XrView* views) {
    *count = 2;
    if (state) {
        state->viewStateFlags = XR_VIEW_STATE_ORIENTATION_VALID_BIT | XR_VIEW_STATE_POSITION_VALID_BIT |
                                XR_VIEW_STATE_ORIENTATION_TRACKED_BIT | XR_VIEW_STATE_POSITION_TRACKED_BIT;
    }
    if (capacity == 0) {
        return XR_SUCCESS;
    }
    for (std::uint32_t eye = 0; eye < 2 && eye < capacity; ++eye) {
        views[eye].pose.position = {eye ? 0.032f : -0.032f, 1.2f, 0.1f};
        views[eye].pose.orientation = {0.0f, 0.6f, 0.0f, 0.8f};
        views[eye].fov = {-0.8f, 0.8f, 0.8f, -0.8f};
    }
    return XR_SUCCESS;
}

// The rows of Frame Generation's trace named `name`, from `id` on (the
// steady time and thread vary).
std::vector<std::string> FrameGenTraceRows(const std::string& csv, const std::string& name) {
    std::vector<std::string> rows;
    std::istringstream lines(csv);
    for (std::string line; std::getline(lines, line);) {
        if (line.rfind(name + ",", 0) != 0) {
            continue;
        }
        std::size_t at = 0;
        for (int field = 0; field < 3 && at != std::string::npos; ++field) {
            at = line.find(',', at + 1);
        }
        rows.push_back(at == std::string::npos ? std::string() : line.substr(at + 1));
    }
    return rows;
}

// Star Citizen under Frame Generation: is its HUD quad VIEW-space, and does it
// submit the poses the runtime gave its xrLocateViews? At debug logging, Frame
// Generation's trace records the game's first quad layer beside its views
// (end.q, end.q0) and the runtime's own answer to its stereo locate (loc,
// loc.v0, loc.v1), each with the kind of space. A count query and a quad
// views locate record nothing.
void TestFrameGenTraceRecordsQuadAndLocates() {
    using Peer = depthxr::TurboFrameTestPeer;
    FakeRuntime runtime;
    runtime.NoOpenFrame();
    TurboHarness harness(runtime, depthxr::TurboPacingMode::kSequenced);
    Peer::FreshSession();
    const auto directory = std::filesystem::temp_directory_path() /
                           ("vxr-framegen-trace-rows-" + std::to_string(GetCurrentProcessId()));
    std::error_code error;
    std::filesystem::remove_all(directory, error);
    // Debug logging, so the session's trace starts with Frame Generation.
    const auto log = Peer::StartRecorder(directory / "framegen.log");
    int executes = 0;
    Peer::PrepareFrameGen(
        TestSession(), [&](const void*, std::string&) { return std::make_unique<FgGpu>(&executes); },
        {FgFormats, FgCreate, FgDestroy, FgImages, FgAcquire, FgWait, FgRelease});
    auto& framegen = Peer::FrameGen();
    Expect(Peer::FrameGenOwnsPacing() && framegen.Trace().Enabled(),
           "Frame Generation did not own pacing with its trace on at debug logging");
    const XrSpace view = reinterpret_cast<XrSpace>(0x5301), local = reinterpret_cast<XrSpace>(0x5302);
    Peer::TrackSpaces(view, local);

    XrFrameState state{XR_TYPE_FRAME_STATE};
    Expect(AppWait(&state) == XR_SUCCESS && AppBegin() == XR_SUCCESS, "The game's frame did not begin");
    XrViewLocateInfo locate{XR_TYPE_VIEW_LOCATE_INFO};
    locate.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    locate.displayTime = state.predictedDisplayTime;
    locate.space = local;
    std::array<XrView, 4> located{};
    for (XrView& eye : located) {
        eye = {XR_TYPE_VIEW};
    }
    std::uint32_t count = 0;
    Expect(Peer::LocateRuntimeViews(locate, 0, &count, nullptr, &LocatedStereoViews) == XR_SUCCESS && count == 2 &&
               Peer::LocateRuntimeViews(locate, 2, &count, located.data(), &LocatedStereoViews) == XR_SUCCESS,
           "The game's stereo locate failed");
    XrViewLocateInfo quad_locate = locate;
    quad_locate.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_QUAD_VARJO;
    Expect(Peer::LocateRuntimeViews(quad_locate, 4, &count, located.data(), &LocatedStereoViews) == XR_SUCCESS,
           "The game's quad views locate failed");

    const XrSwapchain left = reinterpret_cast<XrSwapchain>(0x81), right = reinterpret_cast<XrSwapchain>(0x82);
    const XrSwapchain hud = reinterpret_cast<XrSwapchain>(0x83);
    framegen.TrackSwapchain(left, kFrameGenFormat, 1, XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT);
    framegen.TrackSwapchain(right, kFrameGenFormat, 1, XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT);
    framegen.NoteRelease(left, 1);
    framegen.NoteRelease(right, 1);
    std::array<XrCompositionLayerProjectionView, 2> views{};
    for (int eye = 0; eye < 2; ++eye) {
        views[eye] = {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW};
        views[eye].pose = located[eye].pose;
        views[eye].fov = located[eye].fov;
        views[eye].subImage.swapchain = eye ? right : left;
        views[eye].subImage.imageRect = {{0, 0}, {1024, 1024}};
    }
    XrCompositionLayerProjection projection{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    projection.space = local;
    projection.viewCount = 2;
    projection.views = views.data();
    XrCompositionLayerQuad quad{XR_TYPE_COMPOSITION_LAYER_QUAD};
    quad.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    quad.space = view;
    quad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    quad.subImage.swapchain = hud;
    quad.subImage.imageRect = {{0, 0}, {2560, 1440}};
    quad.size = {1.6f, 0.9f};
    quad.pose.position = {0.0f, -0.1f, -1.5f};
    quad.pose.orientation.w = 1.0f;
    const std::array<const XrCompositionLayerBaseHeader*, 2> layers{
        reinterpret_cast<const XrCompositionLayerBaseHeader*>(&projection),
        reinterpret_cast<const XrCompositionLayerBaseHeader*>(&quad)};
    XrFrameEndInfo info = FrameEndInfo();
    info.displayTime = state.predictedDisplayTime;
    info.layerCount = 2;
    info.layers = layers.data();
    Expect(Peer::ForwardEndFrame(TestSession(), &info) == XR_SUCCESS, "The game's frame did not end");
    Peer::StopFrameGen(); // and its trace, whose file is then complete
    Peer::EndRecorder();

    auto csv_path = log;
    csv_path.replace_extension(".framegen-trace.csv");
    std::ifstream stream(csv_path, std::ios::binary);
    const std::string csv(std::istreambuf_iterator<char>(stream), {});
    const std::string time = std::to_string(state.predictedDisplayTime);
    const std::string swapchain = std::to_string(reinterpret_cast<std::int64_t>(hud));
    using Rows = std::vector<std::string>;
    // id=layer index, a=kind (1 VIEW), b c=size (um), d=swapchain, e=eye.
    Expect(FrameGenTraceRows(csv, "end.q") == Rows{"1,1,1600000,900000," + swapchain + ",0,0"},
           "The trace did not record the game's quad layer with its space's kind, size, swapchain and eye");
    // id=kind; a b c=position (um), d e f=orientation xyz (1e-6).
    Expect(FrameGenTraceRows(csv, "end.q0") == Rows{"1,0,-100000,-1500000,0,0,0"},
           "The trace did not record the game's quad pose");
    // a=time asked, b=kind (2 LOCAL), c=views, d=view state flags, e=the time
    // located (the pose time: the time asked, without over-prediction dampening).
    Expect(FrameGenTraceRows(csv, "loc") == Rows{"0," + time + ",2,2,15," + time + ",0"},
           "The trace did not record the game's stereo locate once (not its count query or quad views locate)");
    Expect(FrameGenTraceRows(csv, "loc.v0") == Rows{"0,-32000,1200000,100000,0,600000,0"} &&
               FrameGenTraceRows(csv, "loc.v1") == Rows{"0,32000,1200000,100000,0,600000,0"},
           "The trace did not record the runtime's located poses");
    Expect(FrameGenTraceRows(csv, "end.v0") == Rows{"0,-32000,1200000,100000,0,600000,0"},
           "The game's submitted pose did not show beside the runtime's (end.v0)");
    Peer::ForgetSpaces(view, local);
    Peer::ReleaseLog(directory / "released.log");
    std::filesystem::remove_all(directory, error);
}

// With Depth's convergence set, the application is given (and submits)
// focus FOVs LocateViews shifted. The submitted focus check compares them
// with those, not with the runtime's raw ones: a game that submits what it
// located is no mismatch (it read as one on every frame).
void TestVarjoNativeSubmittedFocusWithConvergence() {
    using Peer = depthxr::TurboFrameTestPeer;
    Peer::PrepareVarjoNative(&VarjoLocateViews, &VarjoEndFrame);
    Peer::ConvergeVarjoDepth(0.05);
    const auto frame = [&](XrTime time, float extra_left) {
        XrViewLocateInfo locate{XR_TYPE_VIEW_LOCATE_INFO};
        locate.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO_WITH_FOVEATED_INSET;
        locate.displayTime = time;
        XrViewState state{XR_TYPE_VIEW_STATE};
        std::array<XrView, 4> located{};
        for (auto& view : located) view = {XR_TYPE_VIEW};
        std::uint32_t count = 0;
        Expect(Peer::Layer().LocateViews(TestSession(), &locate, &state, 4, &count, located.data()) == XR_SUCCESS &&
                   count == 4,
               "A native Varjo locate with convergence failed");
        Expect(located[2].fov.angleLeft != kVarjoFocusFov.angleLeft,
               "Convergence did not shift the located focus FOV (the test would prove nothing)");
        std::array<XrCompositionLayerProjectionView, 4> views{};
        for (std::uint32_t view = 0; view < 4; ++view) {
            views[view] = {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW};
            views[view].pose = located[view].pose;
            views[view].fov = located[view].fov;
            views[view].subImage.swapchain = reinterpret_cast<XrSwapchain>(static_cast<std::uintptr_t>(0x91 + view));
            views[view].subImage.imageRect = {{0, 0}, {1024, 1024}};
        }
        views[2].fov.angleLeft += extra_left;
        XrCompositionLayerProjection projection{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
        projection.viewCount = 4;
        projection.views = views.data();
        const auto* layer = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&projection);
        XrFrameEndInfo info = FrameEndInfo();
        info.displayTime = time;
        info.layerCount = 1;
        info.layers = &layer;
        Expect(Peer::Layer().EndFrame(TestSession(), &info) == XR_SUCCESS, "A native Varjo frame did not end");
    };
    using Counts = std::array<std::uint64_t, 3>;
    frame(31'000'000'000, 0.0f);
    Expect(Peer::VarjoSubmittedFocus() == Counts{1, 0, 0},
           "Focus views submitted as located with convergence were counted as a mismatch");
    frame(31'011'111'111, -0.01f);
    Expect(Peer::VarjoSubmittedFocus() == Counts{2, 1, 0},
           "Focus views submitted with other FOVs than located (with convergence) were not counted");
    Peer::EndVarjoNative();
}

// DCS World on PimaxXR's native quad views: the runtime shows the focus views
// with the FOVs it located for the frame's display time, whatever the game
// submits (the game's own are not right, hence the runtime's quirk). What it
// shows of each focus view must stand to what the game rendered as the
// periphery does, with Depth's convergence set: as rendered without Depth
// Anchor, shifted back to the runtime's own with it. A locate of VectorXR's
// own at the game's display time must not replace the game's entry.
void TestPimaxDcsFocusFovQuirk() {
    using Peer = depthxr::TurboFrameTestPeer;
    for (const bool anchor : {false, true}) {
        g_pimax_dcs = {};
        Peer::PrepareVarjoNative(&PimaxDcsLocateViews, &PimaxDcsEndFrame);
        Peer::ConvergeVarjoDepth(0.05);
        Peer::PimaxDcs(anchor);
        Expect(Peer::TakesFocusFovsFromLocate("PimaxXR (Unofficial)") &&
                   !Peer::TakesFocusFovsFromLocate("Varjo OpenXR Runtime") &&
                   !Peer::TakesFocusFovsFromLocate("Some other native quad views runtime"),
               "Only a Pimax runtime is taken to show DCS's focus views with its located FOVs");
        const XrTime time = 32'000'000'000 + (anchor ? 11'111'111 : 0);
        XrViewLocateFoveatedRenderingVARJO foveated{XR_TYPE_VIEW_LOCATE_FOVEATED_RENDERING_VARJO};
        foveated.foveatedRenderingActive = XR_TRUE;
        XrViewLocateInfo locate{XR_TYPE_VIEW_LOCATE_INFO, &foveated};
        locate.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO_WITH_FOVEATED_INSET;
        locate.displayTime = time;
        XrViewState state{XR_TYPE_VIEW_STATE};
        std::array<XrView, 4> located{};
        for (auto& view : located) view = {XR_TYPE_VIEW};
        std::uint32_t count = 0;
        Expect(Peer::Layer().LocateViews(TestSession(), &locate, &state, 4, &count, located.data()) == XR_SUCCESS &&
                   count == 4,
               "A PimaxXR quad locate failed");
        Expect(located[0].fov.angleLeft != kPimaxPeripheryFov.angleLeft,
               "Convergence did not shift the periphery (the test would prove nothing)");
        std::array<XrCompositionLayerProjectionView, 4> views{};
        for (std::uint32_t view = 0; view < 4; ++view) {
            views[view] = {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW};
            views[view].pose = located[view].pose;
            // DCS submits its focus views with other FOVs than located.
            views[view].fov = view < 2 ? located[view].fov : kPimaxFixedFocusFov;
            views[view].subImage.swapchain = reinterpret_cast<XrSwapchain>(static_cast<std::uintptr_t>(0x91 + view));
            views[view].subImage.imageRect = {{0, 0}, {1024, 1024}};
        }
        XrCompositionLayerProjection projection{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
        projection.viewCount = 4;
        projection.views = views.data();
        const auto* layer = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&projection);
        XrFrameEndInfo info = FrameEndInfo();
        info.displayTime = time;
        info.layerCount = 1;
        info.layers = &layer;
        Expect(Peer::Layer().EndFrame(TestSession(), &info) == XR_SUCCESS && g_pimax_dcs.ends == 1,
               "A PimaxXR quad frame did not end");
        const std::string mode = anchor ? "with Depth Anchor" : "without Depth Anchor";
        // Convergence moves each view's projection centre by one tangent.
        const auto moved = [](const XrFovf& shown, const XrFovf& rendered) {
            return std::tan(static_cast<double>(shown.angleLeft)) - std::tan(static_cast<double>(rendered.angleLeft));
        };
        for (std::uint32_t eye = 0; eye < 2; ++eye) {
            const double periphery = moved(g_pimax_dcs.shown[eye], located[eye].fov);
            const double focus = moved(g_pimax_dcs.shown[2 + eye], located[2 + eye].fov);
            Expect(std::abs(focus - periphery) < 1e-5,
                   "The focus view must be shown as the periphery is against what was rendered, " + mode +
                       " (eye " + std::to_string(eye) + ": periphery " + std::to_string(periphery) + ", focus " +
                       std::to_string(focus) + ")");
        }
        const auto entry = g_pimax_dcs.focus_for_time.at(time);
        Expect(Peer::EyeOffsets(time) && g_pimax_dcs.quad_locates[time] == 1 &&
                   entry.first.angleLeft == g_pimax_dcs.focus_for_time.at(time).first.angleLeft &&
                   g_pimax_dcs.focus_for_time.at(time).first.angleLeft == kPimaxGazeFocusFov.angleLeft,
               "Pivot's eye offsets must not replace the game's focus FOVs at its display time, " + mode);
        Peer::EndPimaxDcs();
        Peer::EndVarjoNative();
    }
}

// A settings file with a key this layer does not know (a newer app's) still
// loads. Each unknown key is logged once per log: at the first load, not again
// on reloads, and a reload that adds one logs only that one; the next
// instance's new log shows them all again. A reload that fails to parse keeps
// the last good config, as before.
void TestConfigWarningsLoggedOncePerKey() {
    const auto directory = std::filesystem::temp_directory_path() /
                           ("vectorxr-config-warnings-" + std::to_string(GetCurrentProcessId()));
    std::filesystem::remove_all(directory);
    std::filesystem::create_directories(directory);
    const auto config = directory / "settings.json";
    int revision = 0;
    const auto write = [&](const std::string& osd) {
        {
            std::ofstream stream(config, std::ios::binary | std::ios::trunc);
            stream << R"({"version":3,"core":{"enabled":true,"osd":)" << osd
                   << R"(},"applications":[],"modules":{"depthxr":{"enabled":false},"pivotxr":{"enabled":false},)"
                   << R"("framegen":{"enabled":false,"presenter":true}}})";
        }
        // A distinct write time for every revision, as the watcher compares them.
        std::filesystem::last_write_time(config, std::filesystem::file_time_type::clock::now() +
                                                     std::chrono::seconds(++revision));
    };
    const std::string presenter = "Config warning: Unknown field ignored: modules.framegen.presenter";
    const std::string later = "Config warning: Unknown field ignored: core.osd.later";

    write(R"({"scale":40})");
    const auto log = depthxr::TurboFrameTestPeer::LoadConfigFile(config, directory / "config.log");
    Expect(depthxr::TurboFrameTestPeer::LoadedConfig().core.osd.scale == 40,
           "A config with an unknown key did not load");
    Expect(Occurrences(depthxr::TurboFrameTestPeer::Log(), presenter) == 1,
           "The first load did not log its unknown key once");

    write(R"({"scale":50})");
    depthxr::TurboFrameTestPeer::PollConfigFile();
    std::string text = depthxr::TurboFrameTestPeer::Log();
    Expect(depthxr::TurboFrameTestPeer::LoadedConfig().core.osd.scale == 50 &&
               text.find("Reloaded config from") != std::string::npos,
           "A reload with the same unknown key did not apply");
    Expect(Occurrences(text, presenter) == 1, "A reload logged an already-logged unknown key again");

    write(R"({"scale":60,"later":true})");
    depthxr::TurboFrameTestPeer::PollConfigFile();
    text = depthxr::TurboFrameTestPeer::Log();
    Expect(depthxr::TurboFrameTestPeer::LoadedConfig().core.osd.scale == 60 && Occurrences(text, later) == 1 &&
               Occurrences(text, presenter) == 1,
           "A reload that adds an unknown key did not log only that key, once");

    write(R"({"scale":"big","later":true})");
    depthxr::TurboFrameTestPeer::PollConfigFile();
    text = depthxr::TurboFrameTestPeer::Log();
    Expect(text.find("Failed to parse config: scale must be a number") != std::string::npos &&
               depthxr::TurboFrameTestPeer::LoadedConfig().core.osd.scale == 60,
           "A wrong type beside unknown keys did not fail the reload and keep the last good config");
    Expect(Occurrences(text, later) == 1 && Occurrences(text, presenter) == 1,
           "A failed reload logged unknown keys");

    // The next instance begins a log of its own, which shows each unknown key
    // again, once.
    write(R"({"scale":70,"later":true})");
    const auto next_log = depthxr::TurboFrameTestPeer::LoadConfigFile(config, directory / "next-instance.log");
    text = depthxr::TurboFrameTestPeer::Log();
    Expect(next_log != log && depthxr::TurboFrameTestPeer::LoadedConfig().core.osd.scale == 70,
           "The next instance did not load the settings into a new log");
    Expect(Occurrences(text, presenter) == 1 && Occurrences(text, later) == 1,
           "The next instance's log did not show each unknown key once");

    depthxr::TurboFrameTestPeer::UnloadConfigFile(next_log);
    std::error_code error;
    std::filesystem::remove_all(directory, error);
}

// OpenComposite ends a game's first session and creates the next at once, and
// Virtual Desktop can hand the same handle back: the OSD is drawn in the new
// session without a settings reload (it stayed dark in AMS2 until one).
void TestOsdDrawnWhenTheRuntimeReusesASessionHandle() {
    depthxr::ConfigDocument config;
    config.core.enabled = true;
    config.core.osd.enabled = true;
    const auto [first, second] =
        depthxr::TurboFrameTestPeer::OsdDrawnAcrossReusedHandle(config, TestSession());
    Expect(first, "The OSD was not drawn in a new session");
    Expect(second, "The OSD stayed off in a session whose handle the runtime reused");
}

// VectorXR Enabled (the suite switch) off leaves the layer inert: a Discord
// report found the OSD still drawn with it off. A game started with it off
// draws no OSD; turned off in a Frame Generation session, generation stops,
// its toggle stops listening and the OSD goes; turned back on, all return. A
// Quadviews session keeps its four views until the game restarts, and
// nothing else.
void TestSuiteSwitchLeavesTheLayerInert() {
    depthxr::ConfigDocument config;
    config.core.enabled = false;
    config.core.osd.enabled = true;
    const auto [started_off, reused_off] =
        depthxr::TurboFrameTestPeer::OsdDrawnAcrossReusedHandle(config, TestSession());
    Expect(!started_off && !reused_off, "The OSD was drawn in a session started with VectorXR off");

    const depthxr::ConfigDocument previous = depthxr::TurboFrameTestPeer::LoadedConfig();
    FakeRuntime runtime;
    runtime.NoOpenFrame();
    TurboHarness harness(runtime, depthxr::TurboPacingMode::kSequenced);
    depthxr::TurboFrameTestPeer::FreshSession();
    int executes = 0;
    depthxr::TurboFrameTestPeer::PrepareFrameGen(
        TestSession(), [&](const void*, std::string&) { return std::make_unique<FgGpu>(&executes); },
        {FgFormats, FgCreate, FgDestroy, FgImages, FgAcquire, FgWait, FgRelease});
    const XrSwapchain left = reinterpret_cast<XrSwapchain>(0x91), right = reinterpret_cast<XrSwapchain>(0x92);
    auto& framegen = depthxr::TurboFrameTestPeer::FrameGen();
    framegen.TrackSwapchain(left, kFrameGenFormat, 1, XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT);
    framegen.TrackSwapchain(right, kFrameGenFormat, 1, XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT);
    std::array<XrCompositionLayerProjectionView, 2> views{};
    for (int eye = 0; eye < 2; ++eye) {
        views[eye] = {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW};
        views[eye].pose.orientation.w = 1.0f;
        views[eye].fov = {-0.8f, 0.8f, 0.8f, -0.8f};
        views[eye].subImage.swapchain = eye ? right : left;
        views[eye].subImage.imageRect = {{0, 0}, {1024, 1024}};
    }
    XrCompositionLayerProjection projection{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    projection.viewCount = 2;
    projection.views = views.data();
    const auto* layer = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&projection);
    // The period the app is given over a few frames, the last one's.
    auto frames = [&] {
        XrFrameState state{XR_TYPE_FRAME_STATE};
        for (int i = 0; i < 3; ++i) {
            state = {XR_TYPE_FRAME_STATE};
            Expect(AppWait(&state) == XR_SUCCESS, "Suite switch test: app wait failed");
            Expect(AppBegin() == XR_SUCCESS, "Suite switch test: app begin failed");
            framegen.NoteRelease(left, 1);
            framegen.NoteRelease(right, 1);
            XrFrameEndInfo info = FrameEndInfo();
            info.displayTime = state.predictedDisplayTime;
            info.layerCount = 1;
            info.layers = &layer;
            Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &info) == XR_SUCCESS,
                   "Suite switch test: app end failed");
        }
        return state.predictedDisplayPeriod;
    };

    // Every feature on, Frame Generation at 2x with head prediction.
    config.core.enabled = true;
    config.depthxr.enabled = true;
    config.pivotxr.enabled = true;
    config.quadviews.enabled = true;
    config.turbo.enabled = true;
    config.turbo.metrics_mode = depthxr::TurboMetricsMode::kOff;
    config.framegen.enabled = true;
    config.framegen.defaults.multiplier = depthxr::FrameGenMultiplier::k2;
    config.framegen.defaults.extend_head_prediction = true;
    depthxr::TurboFrameTestPeer::ReloadConfig(config);
    Expect(frames() == 2 * kFrameGenPeriod, "Suite switch test: Frame Generation did not engage");
    const auto on = depthxr::TurboFrameTestPeer::Features();
    Expect(on.osd && on.framegen_toggle_polled, "Suite switch test: the OSD or the Frame Generation toggle was off");

    config.core.enabled = false;
    depthxr::TurboFrameTestPeer::ReloadConfig(config);
    Expect(frames() == kFrameGenPeriod, "Frame Generation kept generating with VectorXR turned off");
    const auto off = depthxr::TurboFrameTestPeer::Features();
    Expect(!off.osd, "The OSD stayed on with VectorXR turned off");
    Expect(!off.framegen_toggle_polled, "The Frame Generation toggle kept listening with VectorXR turned off");

    config.core.enabled = true;
    depthxr::TurboFrameTestPeer::ReloadConfig(config);
    Expect(frames() == 2 * kFrameGenPeriod, "Frame Generation did not return with VectorXR turned back on");
    const auto back = depthxr::TurboFrameTestPeer::Features();
    Expect(back.osd && back.framegen_toggle_polled,
           "The OSD or the Frame Generation toggle did not return with VectorXR turned back on");

    // A running Quadviews session keeps the layer's frame path for its views
    // (core stays on inside), with every other feature off.
    depthxr::TurboFrameTestPeer::QuadViewsSession(TestSession());
    config.core.enabled = false;
    depthxr::TurboFrameTestPeer::ReloadConfig(config);
    const auto latched = depthxr::TurboFrameTestPeer::Features();
    Expect(latched.core, "A Quadviews session lost its frame path with VectorXR turned off");
    Expect(!latched.depth && !latched.pivot && !latched.turbo && !latched.framegen && !latched.head_prediction,
           "A Quadviews session kept a feature on with VectorXR turned off");
    Expect(!latched.osd && !latched.framegen_toggle_polled,
           "A Quadviews session kept the OSD or the Frame Generation toggle with VectorXR turned off");
    Expect(frames() == kFrameGenPeriod, "A Quadviews session kept Frame Generation with VectorXR turned off");

    depthxr::TurboFrameTestPeer::QuadViewsSession(XR_NULL_HANDLE);
    depthxr::TurboFrameTestPeer::StopFrameGen();
    depthxr::TurboFrameTestPeer::ReloadConfig(previous);
}

// Audit 2.21: internal locate clamping must also cover active async Turbo
// fabrication (pipelined wait in flight or handoff shield armed), not only
// sequenced mode.
void TestAsyncFabricationClampsLocateTime() {
    FakeRuntime runtime;
    TurboHarness harness(runtime, depthxr::TurboPacingMode::kAsync);
    const auto end_info = FrameEndInfo();
    Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_SUCCESS &&
               runtime.WaitForWaitExited(1),
           "Async locate-clamp test could not establish async pacing");
    const XrTime runtime_horizon = runtime.NativePredictions().back();
    const XrTime fabricated_future = runtime_horizon + 50'000'000;
    Expect(depthxr::TurboFrameTestPeer::ClampLocateTime(fabricated_future) == runtime_horizon,
           "ClampTurboLocateTime must clamp fabricated future time while async wait is active");
    depthxr::TurboFrameTestPeer::ResetFrameState();
    depthxr::TurboFrameTestPeer::ArmAsyncHandoffForTest(runtime_horizon);
    Expect(depthxr::TurboFrameTestPeer::ClampLocateTime(fabricated_future) == runtime_horizon,
           "ClampTurboLocateTime must clamp fabricated future time while async handoff shield is armed");
    depthxr::TurboFrameTestPeer::ResetFrameState();
}

// After several clean off-thread async waits complete on their own, the runtime
// has proved it is not submit-interlocked. A subsequent late wait must wait for
// completion without probing an unwaited xrBeginFrame (OpenXR 1.0 §10.3).
void TestCleanAsyncWaitsMarkNonInterlocked() {
    FakeRuntime runtime;
    TurboHarness harness(runtime, depthxr::TurboPacingMode::kAsync);
    const auto end_info = FrameEndInfo();
    Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_SUCCESS &&
               runtime.WaitForWaitExited(1), "Clean-wait test could not establish async pacing");
    XrFrameState state{XR_TYPE_FRAME_STATE};
    for (int frame = 0; frame < 3; ++frame) {
        Expect(runtime.WaitForWaitExited(1 + frame), "Previous clean worker wait did not finish");
        Expect(AppWait(&state) == XR_SUCCESS && XR_SUCCEEDED(AppBegin()), "Clean-wait app frame failed");
        Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_SUCCESS,
               "Clean-wait submit failed");
    }
    Expect(depthxr::TurboFrameTestPeer::WaitsBeforeBegin(),
           "Three clean off-thread async waits did not mark the runtime non-interlocked");
    Expect(runtime.WaitForWaitExited(4), "Fourth worker wait did not finish");
    Expect(AppWait(&state) == XR_SUCCESS && XR_SUCCEEDED(AppBegin()), "Pre-hitch app frame failed");
    runtime.BlockWait();
    Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_SUCCESS,
           "Pre-hitch submit failed");
    Expect(AppWait(&state) == XR_SUCCESS && XR_SUCCEEDED(AppBegin()), "Hitch app frame was not fabricated");
    auto release = std::async(std::launch::async, [&runtime] {
        std::this_thread::sleep_for(400ms);
        runtime.ReleaseWait();
    });
    Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_SUCCESS,
           "Late wait after clean async frames failed");
    release.get();
    Expect(runtime.BeginRejections() == 0,
           "A proven non-interlocked runtime was still probed with an unwaited xrBeginFrame");
}

// A failed runtime xrEndFrame consumes the begun frame on OpenXR 1.0 §10.3 /
// VDXR (failed_end_consumes_begun_frame). Session teardown must not issue a
// duplicate empty xrEndFrame (which would return XR_ERROR_CALL_ORDER_INVALID).
void TestFailedEndFrameConsumesBegunFrameForSessionEnd() {
    FakeRuntime runtime;
    TurboHarness harness(runtime, depthxr::TurboPacingMode::kAsync);
    const auto end_info = FrameEndInfo();
    Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_SUCCESS &&
               runtime.WaitForWaitExited(1), "Failed-end test could not establish async pacing");
    XrFrameState state{XR_TYPE_FRAME_STATE};
    Expect(AppWait(&state) == XR_SUCCESS && XR_SUCCEEDED(AppBegin()), "Failed-end app frame failed");
    runtime.SetEndResult(XR_ERROR_RUNTIME_FAILURE, true, 1);
    const int ends_before = runtime.EndCalls();
    Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_ERROR_RUNTIME_FAILURE,
           "Failed runtime xrEndFrame result was not propagated");
    Expect(depthxr::TurboFrameTestPeer::EndFaultedSession() == XR_SUCCESS,
           "xrEndSession failed after a failed runtime xrEndFrame");
    Expect(runtime.EndCalls() == ends_before + 1 && runtime.EndRejections() == 0,
           "xrEndSession issued a duplicate xrEndFrame after a failed submit consumed the frame");
}

// Audit 1.4: when Auto falls back to Sequenced on a late-succeeding async wait
// that already retired on this submit (in split-thread apps like DCS, app_sim
// already fabricated the next frame's wait while turbo_async_wait_ was valid),
// ForwardEndFrame must promote directly to Sequenced kActive and pre-begin the
// next runtime frame so app_render's upcoming xrBeginFrame is swallowed rather
// than hitting the runtime without a wait (XR_ERROR_CALL_ORDER_INVALID).
void TestAutoFallbackOnRetiredLateAsyncWaitSwallowsQueuedBegin() {
    FakeRuntime runtime;
    TurboHarness harness(runtime, depthxr::TurboPacingMode::kAsync);
    depthxr::TurboFrameTestPeer::SetPolicy(depthxr::TurboPacingMode::kAsync,
                                          depthxr::TurboFrameTestPeer::Source::kProbing);
    const auto end_info = FrameEndInfo();
    Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_SUCCESS &&
               runtime.WaitForWaitExited(1), "Fallback handoff test could not establish async pacing");
    XrFrameState state{XR_TYPE_FRAME_STATE};
    // Run 3 clean async frames so the runtime is proven non-interlocked.
    for (int i = 0; i < 3; ++i) {
        Expect(runtime.WaitForWaitExited(1 + i), "Clean async wait did not finish");
        Expect(AppWait(&state) == XR_SUCCESS && XR_SUCCEEDED(AppBegin()), "Clean async app frame failed");
        Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_SUCCESS,
               "Clean async submit failed");
    }
    // Two late-succeeding async waits trigger Probing Auto fallback (threshold=2)
    // right after the second wait retires and arms the handoff shield.
    for (int late = 0; late < 2; ++late) {
        // Each round uses two waits: the late one, and the one its submit starts.
        // That second one must be over before the runtime is blocked again.
        Expect(runtime.WaitForWaitExited(4 + 2 * late), "Pre-late worker wait did not finish");
        Expect(AppWait(&state) == XR_SUCCESS && XR_SUCCEEDED(AppBegin()), "Pre-late app frame failed");
        runtime.BlockWait();
        Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_SUCCESS,
               "Pre-late submit failed");
        // DCS split-thread: app_sim fabricates the NEXT frame's wait while the
        // worker wait is still in flight, before app_render submits the current one.
        Expect(AppWait(&state) == XR_SUCCESS, "Overlapped app_sim wait was not fabricated");
        auto release = std::async(std::launch::async, [&runtime] {
            std::this_thread::sleep_for(350ms);
            runtime.ReleaseWait();
        });
        Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_SUCCESS,
               "Late-wait submit failed");
        release.get();
        // app_render now pops the already-fabricated frame and calls xrBeginFrame.
        Expect(AppBegin() == XR_SUCCESS, "Queued app_render xrBeginFrame failed after late async wait");
    }
    Expect(depthxr::TurboFrameTestPeer::PacingMode() == depthxr::TurboPacingMode::kSequenced &&
               depthxr::TurboFrameTestPeer::SequencedState() == depthxr::TurboFrameTestPeer::ActiveState(),
           "Auto fallback on retired late async wait did not promote directly to Sequenced kActive");
    Expect(runtime.BeginRejections() == 0 && runtime.EndRejections() == 0,
           "Auto fallback on retired late async wait forwarded an unwaited xrBeginFrame");
    Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_SUCCESS,
           "First submit after fallback promotion failed");
    ExpectHealthyFrames(runtime, 16, "Auto fallback on retired late async wait");
}

// 1.6: In split-thread Async Turbo, when app_sim fabricates WaitFrame(N+1)
// while the worker wait for N is still valid and EndFrame(N) then fails with
// XR_ERROR_RUNTIME_FAILURE (cancelling the handoff shield), app_render's
// upcoming BeginFrame(N+1) must issue the owed runtime xrWaitFrame before
// xrBeginFrame instead of triggering XR_ERROR_CALL_ORDER_INVALID.
void TestFailedEndAfterOverlappedFabricatedWaitRecoversOnNextBegin() {
    for (const bool consumes_frame : {false, true}) {
        FakeRuntime runtime;
        TurboHarness harness(runtime, depthxr::TurboPacingMode::kAsync);
        const XrFrameEndInfo end_info = FrameEndInfo();
        // Establish Async Turbo and reach steady state with a pending worker wait.
        ExpectHealthyFrames(runtime, 4, "1.6 warmup");
        // DCS split-thread: frame N runs Wait(N)+Begin(N), then app_sim
        // fabricates Wait(N+1) while worker wait N is still pending, BEFORE
        // app_render ends frame N.
        XrFrameState state_n{XR_TYPE_FRAME_STATE};
        XrFrameState state_next{XR_TYPE_FRAME_STATE};
        Expect(AppWait(&state_n) == XR_SUCCESS && XR_SUCCEEDED(AppBegin()), "1.6: frame N wait+begin");
        Expect(AppWait(&state_next) == XR_SUCCESS, "1.6: overlapped fabricated wait N+1");
        // app_render submits frame N and the runtime rejects xrEndFrame.
        runtime.SetEndResult(XR_ERROR_RUNTIME_FAILURE, consumes_frame);
        Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_ERROR_RUNTIME_FAILURE,
               "1.6: injected EndFrame failure must propagate");
        runtime.SetEndResult(XR_SUCCESS);
        // app_render now begins frame N+1 (which had a fabricated wait and no
        // pass-through runtime wait). BeginFrame must issue the owed runtime
        // xrWaitFrame first so the runtime never returns XR_ERROR_CALL_ORDER_INVALID.
        const XrResult begin_res = AppBegin();
        Expect(consumes_frame ? (begin_res == XR_SUCCESS) : XR_SUCCEEDED(begin_res),
               "1.6: BeginFrame after cancelled handoff must succeed (no CALL_ORDER_INVALID)");
        Expect(runtime.BeginRejections() == 0, "1.6: runtime must see zero unwaited xrBeginFrame calls");
        Expect(depthxr::TurboFrameTestPeer::ForwardEndFrame(TestSession(), &end_info) == XR_SUCCESS,
               "1.6: recovery frame EndFrame must succeed");
        ExpectHealthyFrames(runtime, 6, "1.6 post-recovery frames");
    }
}

// E1-3: CompleteTurboRecoveryBounded and StopTurboIoWorker must remain bounded
// when host filesystem I/O blocks the Turbo I/O worker, detaching the worker
// without racing on TurboRecoveryGuard.
void TestCompleteTurboRecoveryAndStopBoundedOnStuckIo() {
    using Peer = depthxr::TurboFrameTestPeer;
    std::mutex m;
    std::condition_variable cv;
    bool task_entered = false;
    bool allow_exit = false;
    bool task_exited = false;
    Peer::EnqueueIo([&] {
        std::unique_lock<std::mutex> lk(m);
        task_entered = true;
        cv.notify_all();
        cv.wait_for(lk, std::chrono::seconds(5), [&] { return allow_exit; });
        task_exited = true;
        cv.notify_all();
    });
    {
        std::unique_lock<std::mutex> lk(m);
        Expect(cv.wait_for(lk, std::chrono::seconds(2), [&] { return task_entered; }),
               "E1-3: stuck I/O task never started");
    }
    const auto complete_start = std::chrono::steady_clock::now();
    const bool drained = Peer::CompleteRecoveryBounded(std::chrono::milliseconds(80));
    const auto complete_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - complete_start).count();
    Expect(!drained && complete_ms < 500, "E1-3: CompleteTurboRecoveryBounded must return false boundedly on stuck I/O");

    const auto stop_start = std::chrono::steady_clock::now();
    Peer::StopIoWorkerBounded(std::chrono::milliseconds(80));
    const auto stop_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - stop_start).count();
    Expect(stop_ms < 500, "E1-3: StopTurboIoWorker must detach boundedly when I/O worker is stuck");

    // Verify the replacement TurboIoState accepts and runs new tasks cleanly.
    std::atomic<bool> fresh_ran{false};
    Peer::EnqueueIo([&] { fresh_ran.store(true, std::memory_order_release); });
    Expect(Peer::DrainIo(std::chrono::milliseconds(1000)) && fresh_ran.load(std::memory_order_acquire),
           "E1-3: fresh TurboIoState after detach must execute new work");

    {
        std::scoped_lock lk(m);
        allow_exit = true;
        cv.notify_all();
    }
    {
        std::unique_lock<std::mutex> lk(m);
        Expect(cv.wait_for(lk, std::chrono::seconds(2), [&] { return task_exited; }),
               "E1-3: detached worker must finish cleanly once blocked I/O returns");
    }
}

// E1-4: TryTurboAutoFallbackLocked must honor TurboRecoveryGuard::Prepare
// failure when the recovery archive is unwritable and refuse to engage
// Sequenced pacing.
void TestAutoFallbackRefusesSequencedWhenRecoveryPrepareFails() {
    using Peer = depthxr::TurboFrameTestPeer;
    wchar_t exe_path[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exe_path, MAX_PATH);
    const std::filesystem::path root =
        std::filesystem::path(exe_path).parent_path() / "turbo-e1-4-unwritable-test";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    std::filesystem::create_directories(root, ec);

    FakeRuntime runtime;
    TurboHarness harness(runtime, depthxr::TurboPacingMode::kAsync);
    Peer::SetPolicy(depthxr::TurboPacingMode::kAsync, Peer::Source::kProbing);
    Peer::ConfigureRecovery(root);
    Expect(Peer::PrepareRecovery(true, false, "async"), "E1-4: initial async recovery Prepare must arm marker");
    // Block `faults` directory creation by placing a regular file at `root/faults`.
    {
        std::ofstream blocker(root / "faults", std::ios::binary | std::ios::trunc);
        blocker << "block-directory";
    }
    const bool fallback_allowed = Peer::TryAutoFallback("E1-4 unwritable recovery test.", false);
    Expect(!fallback_allowed, "E1-4: TryTurboAutoFallbackLocked must return false when Prepare fails");
    Expect(Peer::RecoveryBlocked(), "E1-4: turbo_recovery_blocked_ must latch true on Prepare failure");
    Expect(Peer::PacingMode() == depthxr::TurboPacingMode::kAsync &&
               Peer::SequencedState() != Peer::ActiveState(),
           "E1-4: Auto fallback must not engage Sequenced pacing when recovery Prepare fails");
    Peer::ClearRecoveryConfig();
    std::filesystem::remove_all(root, ec);
}

int main(int /*argc*/, char** /*argv*/) {
    TestHandoverKeepsBlockedPollShielded();
    TestPredictionDuringFrameThreadHandover();
    // Runtime-profile and fault-recovery simulations: none may stop frame
    // forwarding, block the application unboundedly, or stack a runtime wait.
    TestConformantLateWaitIsWaitedFor();
    TestStuckWaitDropsFrameThenResumes();
    TestHeldWaitKeepsFrameLoopRunning();
    TestHeldWaitStillReachesSessionEnd();
    TestInterlockedRuntimeAutoFallsBackToSequenced();
    TestInterlockedForcedAsyncSuspendsAndKeepsRunning();
    TestOwnershipDesyncRecoversInSession();
    TestSampledBurstsKeepRuntimeCalls();
    TestFailedBeginProbesBeforeWaiting(false);
    TestFailedBeginProbesBeforeWaiting(true);
    TestAsyncWaitFailureRecoversOnFrameThread();
    TestCompensationWaitFailureRetriesNextFrame();
    TestSequencedPostSubmitFailureRecovers(false);
    TestSequencedPostSubmitFailureRecovers(true);
    for (const auto error : {XR_ERROR_SESSION_LOST, XR_ERROR_INSTANCE_LOST, XR_ERROR_SESSION_NOT_RUNNING})
        TestSessionEndingWaitDoesNotCreateSafetyFault(error);
    TestRejectedEndRecovers(false);
    TestRejectedEndRecovers(true);
    TestPersistentFailuresSuspendWithoutStoppingFrames();
    TestSessionEndReleasesInterlockedWait();
    TestSessionEndWithStuckWaitIsBounded();
    TestWorkerStopAfterStuckSessionEndIsBounded();
    TestDestroySessionWithStuckWaitKeepsTheRuntimeSession();
    TestSameSessionRestartDoesNotOverlapAbandonedTurboWait();
    TestTurboP7StalledWaitScenarios();
    TestWaitThreadFailuresAreActedOnByTheFrameThread();
    TestHealthyPipelineRetainsStrictOrder(depthxr::TurboPacingMode::kAsync);
    TestHealthyPipelineRetainsStrictOrder(depthxr::TurboPacingMode::kSequenced);
    TestStaleDisplayTimeRaisedToRuntimeFloor();
    TestRuntimeFloorNeverAboveOwnPrediction();
    TestSequencedPollDuringRuntimeWaitGetsNextPrediction();
    TestAsyncAppFramesTargetTheirRuntimeFrame();
    TestAsyncUnechoedAbandonedFramesDoNotLead();
    TestAsyncTwoThreadFramesNeedNoRaise();
    TestSequencedAppFramesTargetTheirRuntimeFrame();
    TestSequencedTwoThreadFramesNeedNoRaise();
    TestUpstreamTurboDetectorWindow();
    TestUpstreamToolkitTurboStandsAside();
    TestFrameGenOwnsFramePacing();
    TestConfigReloadWhileFrameGenOwnsPacing();
    TestAsyncTogglePreservesQueuedFrame(false);
    TestAsyncTogglePreservesQueuedFrame(true);
    TestAsyncReleaseHandsOverToFrameThread(false);
    TestAsyncReleaseHandsOverToFrameThread(true);
    TestAsyncRecoupleStallReleasesPipeline();
    TestMetricsPauseFlushesWithoutAnotherFrame();
    TestExperimentalSubmitGate(true);
    TestExperimentalSubmitGate(false);
    TestExperimentalSubmitGate(true, true);
    TestExperimentalPredictionAndLimiter();
    TestStartupFailuresDoNotQuarantineTurbo();
    TestSubmissionFailureRestartsStabilityWindow();
    TestAsyncHandoffCoversEndFrameWindow();
    TestAsyncSecondPollWaitsForPublishedRuntimeWait();
    TestAsyncSubmitFailureCancelsHandoff();
    TestAsyncFabricationClampsLocateTime();
    TestCleanAsyncWaitsMarkNonInterlocked();
    TestFailedEndFrameConsumesBegunFrameForSessionEnd();
    TestAutoFallbackOnRetiredLateAsyncWaitSwallowsQueuedBegin();
    TestFailedEndAfterOverlappedFabricatedWaitRecoversOnNextBegin();
    TestCompleteTurboRecoveryAndStopBoundedOnStuckIo();
    TestAutoFallbackRefusesSequencedWhenRecoveryPrepareFails();
    TestSequencedHandshakeAndSteadyStateOrdering();
    TestPredictionHistoryIsBoundedAndSessionLocal();
    TestSequencedPredictionOverlapReplay(false);
    TestSequencedPredictionOverlapReplay(true);
    TestAsyncTimestampFailureWithoutMonotonicCorrection();
    TestRepeatedSubmissionFailuresSuspend();
    TestAutoSubmissionErrorsTryBothModes();
    TestAutoHasNoRuntimeMappings();
    TestSequencedStallPolicySuspends();
    TestProbeGuardScriptedTimes();
    TestAutoProbeGraceIgnoresEngagementStalls();
    TestInterlockedRuntimeAutoFallsBackAfterProbeGrace();
    TestEarlyProbeFailureVerdictIsProvisional();
    TestSequencedVerdictReprobe();
    TestRuntimePacingReprobeReasons();
    Expect(depthxr::TurboFrameTestPeer::OsdStateTransitions(), "OSD lost enabled/off Turbo or applied/ready/disabled Pivot state");
    TestVarjoNativeSubmittedFocusCountsEveryFrame();
    TestVarjoDeferredReleasesKeepFrameGenUnblocked();
    TestFrameGenSessionKeepsShownLayersLazy();
    TestQueueSlowRuntimeDiagnosticsAreOptInAndBounded();
    TestVarjoNativeSubmittedFocusWithConvergence();
    TestPimaxDcsFocusFovQuirk();
    TestTopologyFollowsFrameGenClaimsApart();
    TestQuadViewsInactiveReasons();
    TestQuadViewsOsdTagFollowsBegunConfiguration();
    TestOsdDrawnWhenTheRuntimeReusesASessionHandle();
    TestSuiteSwitchLeavesTheLayerInert();
    // Last: it points the layer's log at a file of its own.
    TestConfigWarningsLoggedOncePerKey();
    TestRecoveryBlockLogsWhatTurboDoes();
    TestDestroySessionRecordsUntilTheSessionIsGone();
    TestEndSessionRecordsAPresenterLeftInTheRuntime();
    TestMetricsBindingResetWaitsForTheFrameThread();
    TestFramePacingLineUnderFrameGen();
    TestDestroySpaceLetsGoBeforeTheRuntime();
    TestTopologyNamesLayerSpaces();
    TestRecorderRecordsViewSpaceLocates();
    TestFrameGenTraceRecordsQuadAndLocates();
    std::cout << "depthxr_turbo_frame_tests passed\n";
    return 0;
}
