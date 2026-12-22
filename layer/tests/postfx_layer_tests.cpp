// Sharpening & Color through the layer, against a stand-in runtime and a
// stand-in GPU: the frame that goes on names the layer's processed images
// (every view or none), keeps each view's chain (the depth it carries) and
// every other layer, and is the game's own frame whenever anything fails;
// neutral settings do nothing; in a session Frame Generation paces the pass
// runs before it (Frame Generation is told of every release of the pass's
// images, the game's own swapchains stop holding its frames back, the four
// quad views it composes itself are left alone, and the frames of that route
// the layer composed get the color without the sharpening);
// Performance Crop's smaller rectangles get targets of their size; a
// screenshot finds the processed image; and the status the app reads.
#include <windows.h>
#include <d3d11.h>
#include <openxr/openxr_platform.h>

#include "depthxr/openxr_layer.h"
#include "depthxr/image_postfx.h"
#include "depthxr/submitted_image.h"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <optional>
#include <stdexcept>
#include <functional>
#include <string>
#include <thread>
#include <vector>

namespace {

const XrSession kSession = reinterpret_cast<XrSession>(std::uintptr_t{0x51});
const XrSpace kLocalSpace = reinterpret_cast<XrSpace>(std::uintptr_t{2});
const XrSwapchain kColor = reinterpret_cast<XrSwapchain>(std::uintptr_t{0xc0});
const XrSwapchain kDepth = reinterpret_cast<XrSwapchain>(std::uintptr_t{0xd0});
const XrSwapchain kHud = reinterpret_cast<XrSwapchain>(std::uintptr_t{0xe0});
constexpr std::int64_t kFormat = 29; // DXGI_FORMAT_R8G8B8A8_UNORM_SRGB
constexpr std::int64_t kDepthFormat = 40; // DXGI_FORMAT_D32_FLOAT

int checks = 0;

void Expect(bool condition, const std::string& message) {
    ++checks;
    if (!condition) {
        throw std::runtime_error(message);
    }
}

// The runtime's side of the layer's own swapchains.
struct FakeRuntime {
    struct Swapchain {
        XrSwapchainCreateInfo info{};
        std::uint32_t next{0};
        bool acquired{false};
        bool waited{false};
    };
    inline static std::map<XrSwapchain, Swapchain> swapchains;
    inline static std::uintptr_t next_handle = 0x1000;
    inline static int creates = 0, destroys = 0, acquires = 0, waits = 0, releases = 0;
    inline static XrResult create_result = XR_SUCCESS;
    // The wait of the n-th swapchain made (0: none) times out.
    inline static XrSwapchain timeout_for = XR_NULL_HANDLE;
    // The longest any wait was allowed to take.
    inline static XrDuration longest_timeout = 0;
    // xrEndFrame: what it answers, what it was given, and what runs while
    // the frame is "inside the runtime".
    inline static XrResult end_result = XR_SUCCESS;
    inline static int ends = 0;
    inline static std::function<void(const XrFrameEndInfo&)> during_end;
    // The thread each swapchain was destroyed on.
    inline static std::vector<std::thread::id> destroyed_on;

    static XrResult XRAPI_CALL EndFrame(XrSession, const XrFrameEndInfo* info) {
        ++ends;
        if (during_end) during_end(*info);
        return end_result;
    }

    static void Reset() {
        end_result = XR_SUCCESS;
        ends = 0;
        during_end = nullptr;
        destroyed_on.clear();
        swapchains.clear();
        next_handle = 0x1000;
        creates = destroys = acquires = waits = releases = 0;
        create_result = XR_SUCCESS;
        timeout_for = XR_NULL_HANDLE;
        longest_timeout = 0;
    }
    static XrResult XRAPI_CALL Create(XrSession, const XrSwapchainCreateInfo* info, XrSwapchain* swapchain) {
        ++creates;
        if (XR_FAILED(create_result)) return create_result;
        *swapchain = reinterpret_cast<XrSwapchain>(next_handle++);
        swapchains[*swapchain].info = *info;
        return XR_SUCCESS;
    }
    static XrResult XRAPI_CALL Destroy(XrSwapchain swapchain) {
        ++destroys;
        destroyed_on.push_back(std::this_thread::get_id());
        return swapchains.erase(swapchain) ? XR_SUCCESS : XR_ERROR_HANDLE_INVALID;
    }
    static XrResult XRAPI_CALL Enumerate(XrSwapchain swapchain, uint32_t capacity, uint32_t* count,
                                         XrSwapchainImageBaseHeader* images) {
        *count = 3;
        if (capacity == 0) return XR_SUCCESS;
        if (capacity < 3 || images->type != XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR) return XR_ERROR_VALIDATION_FAILURE;
        auto* typed = reinterpret_cast<XrSwapchainImageD3D11KHR*>(images);
        for (uint32_t i = 0; i < 3; ++i) {
            // Never dereferenced: the stand-in GPU only counts them.
            typed[i].texture =
                reinterpret_cast<ID3D11Texture2D*>(reinterpret_cast<std::uintptr_t>(swapchain) * 16 + i + 1);
        }
        return XR_SUCCESS;
    }
    static XrResult XRAPI_CALL Acquire(XrSwapchain swapchain, const XrSwapchainImageAcquireInfo*, uint32_t* index) {
        ++acquires;
        Swapchain& state = swapchains.at(swapchain);
        if (state.acquired) return XR_ERROR_CALL_ORDER_INVALID;
        state.acquired = true;
        *index = state.next;
        state.next = (state.next + 1) % 3;
        return XR_SUCCESS;
    }
    static XrResult XRAPI_CALL Wait(XrSwapchain swapchain, const XrSwapchainImageWaitInfo* info) {
        ++waits;
        longest_timeout = std::max(longest_timeout, info ? info->timeout : XR_INFINITE_DURATION);
        Swapchain& state = swapchains.at(swapchain);
        if (!state.acquired || state.waited) return XR_ERROR_CALL_ORDER_INVALID;
        if (swapchain == timeout_for) return XR_TIMEOUT_EXPIRED;
        state.waited = true;
        return XR_SUCCESS;
    }
    static XrResult XRAPI_CALL Release(XrSwapchain swapchain, const XrSwapchainImageReleaseInfo*) {
        ++releases;
        Swapchain& state = swapchains.at(swapchain);
        if (!state.waited) return XR_ERROR_CALL_ORDER_INVALID;
        state.waited = false;
        state.acquired = false;
        return XR_SUCCESS;
    }
};

// Records what the layer asks of the GPU and draws nothing.
class FakeGpu final : public depthxr::SubmittedImageGpu {
  public:
    struct Draw {
        depthxr::SubmittedView view;
        XrSwapchain target{XR_NULL_HANDLE};
        std::uint32_t target_image{0};
        std::uint32_t width{0}, height{0};
        std::int64_t format{0};
        depthxr::PostFxConstants constants;
        std::int32_t offset_x{0}, offset_y{0};
    };
    std::map<XrSwapchain, std::uint32_t> tracked;
    std::vector<Draw> draws;
    int begins{0}, ends{0};
    bool supports{true};
    bool fail_begin{false};
    int fail_draw{-1}; // the n-th draw of a pass
    bool fail_end{false};
    int pass_draws{0};
    bool open{false};
    XrSwapchainUsageFlags preferred{XR_SWAPCHAIN_USAGE_SAMPLED_BIT};

    const char* Name() const override { return "stand-in"; }
    depthxr::SubmittedImageApi Api() const override { return depthxr::SubmittedImageApi::kD3D11; }
    XrSwapchainUsageFlags PreferredProcessUsage() const override { return preferred; }
    bool Track(XrSwapchain swapchain, const XrSwapchainImageBaseHeader*, std::uint32_t count, std::string&) override {
        tracked[swapchain] = count;
        return true;
    }
    void Forget(XrSwapchain swapchain) override { tracked.erase(swapchain); }
    bool Tracked(XrSwapchain swapchain) const override { return tracked.count(swapchain) != 0; }
    // `reads`: readbacks start and never finish (presses stay in flight).
    bool reads{false};
    std::uint64_t tickets{0};
    std::uint64_t Readback(const depthxr::SubmittedView&, std::string&) override { return reads ? ++tickets : 0; }
    depthxr::ReadbackState Poll(std::uint64_t, depthxr::SubmittedPixels&, std::string&) override {
        return reads ? depthxr::ReadbackState::kPending : depthxr::ReadbackState::kNone;
    }
    void Finish(std::uint64_t) override {}
    bool SupportsProcess() const override { return supports; }
    bool BeginProcess(std::string& error) override {
        ++begins;
        if (fail_begin) {
            error = "the pass cannot begin";
            return false;
        }
        open = true;
        pass_draws = 0;
        return true;
    }
    bool Process(const depthxr::SubmittedView& view, const depthxr::LayerSwapchainTarget& target,
                 const depthxr::PostFxConstants& constants, std::string& error) override {
        if (!open || !Tracked(view.swapchain) || !Tracked(target.swapchain)) {
            error = "not begun or not tracked";
            return false;
        }
        if (pass_draws++ == fail_draw) {
            error = "the draw failed";
            return false;
        }
        draws.push_back({view, target.swapchain, target.image_index, target.width, target.height, target.format, constants,
                         target.offset_x, target.offset_y});
        return true;
    }
    bool EndProcess(std::string& error) override {
        ++ends;
        open = false;
        if (fail_end) {
            error = "the pass cannot end";
            return false;
        }
        return true;
    }
    void Reset() override { tracked.clear(); }
};

depthxr::ImageSettings Settings(double sharpness, double saturation = 50.0) {
    depthxr::ImageSettings settings;
    settings.sharpness = sharpness;
    settings.saturation = saturation;
    return settings;
}

// A game's stereo frame: both eyes in one double-wide image, each view with
// its depth chained, and a HUD quad after the projection.
struct GameFrame {
    XrCompositionLayerDepthInfoKHR depth[4]{};
    XrCompositionLayerProjectionView views[4]{};
    XrCompositionLayerProjection projection{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    XrCompositionLayerQuad quad{XR_TYPE_COMPOSITION_LAYER_QUAD};
    const XrCompositionLayerBaseHeader* layers[2]{};
    XrFrameEndInfo info{XR_TYPE_FRAME_END_INFO};

    explicit GameFrame(int32_t eye_width = 1000, int32_t eye_height = 900, uint32_t view_count = 2,
                       bool with_depth = true) {
        for (uint32_t i = 0; i < view_count; ++i) {
            depth[i] = {XR_TYPE_COMPOSITION_LAYER_DEPTH_INFO_KHR};
            depth[i].subImage.swapchain = kDepth;
            depth[i].subImage.imageRect = {{static_cast<int32_t>(i % 2) * eye_width, 0}, {eye_width, eye_height}};
            depth[i].minDepth = 0.0f;
            depth[i].maxDepth = 1.0f;
            depth[i].nearZ = 0.1f;
            depth[i].farZ = 100.0f;
            views[i] = {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW};
            views[i].next = with_depth ? &depth[i] : nullptr;
            views[i].pose = {{0.0f, 0.0f, 0.0f, 1.0f}, {i == 0 ? -0.032f : 0.032f, 1.6f, 0.0f}};
            views[i].fov = {-0.9f, 0.8f, 0.85f, -0.9f};
            views[i].subImage.swapchain = kColor;
            views[i].subImage.imageRect = {{static_cast<int32_t>(i % 2) * eye_width, 0}, {eye_width, eye_height}};
            views[i].subImage.imageArrayIndex = i / 2;
        }
        projection.space = kLocalSpace;
        projection.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
        projection.viewCount = view_count;
        projection.views = views;
        quad.space = kLocalSpace;
        quad.subImage.swapchain = kHud;
        quad.subImage.imageRect = {{0, 0}, {512, 512}};
        layers[0] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&projection);
        layers[1] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&quad);
        info.displayTime = 1'000'000;
        info.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
        info.layerCount = 2;
        info.layers = layers;
    }
};

} // namespace

namespace depthxr {

class PostProcessTestPeer {
  public:
    static OpenXrLayer& Layer() { return OpenXrLayer::Instance(); }

    // A fresh session whose game has a double-wide two-slice color swapchain
    // (image 1 released last), with the module resolved as given.
    static FakeGpu* Start(const ImageSettings& image, bool enabled = true, bool with_gpu = true) {
        auto& layer = Layer();
        layer.ResetInstanceState();
        layer.ResetSessionState();
        layer.config_ = {};
        layer.has_loaded_config_ = true;
        layer.active_session_ = kSession;
        layer.resolved_settings_ = {};
        layer.resolved_settings_.core.enabled = true;
        layer.resolved_settings_generation_ = layer.config_generation_;
        layer.resolved_settings_session_ = layer.active_session_;
        layer.next_create_swapchain_ = &FakeRuntime::Create;
        layer.next_destroy_swapchain_ = &FakeRuntime::Destroy;
        layer.next_enumerate_swapchain_images_ = &FakeRuntime::Enumerate;
        layer.next_acquire_swapchain_image_ = &FakeRuntime::Acquire;
        layer.next_wait_swapchain_image_ = &FakeRuntime::Wait;
        layer.next_release_swapchain_image_ = &FakeRuntime::Release;
        layer.next_end_frame_ = &FakeRuntime::EndFrame;
        FakeRuntime::Reset();
        std::scoped_lock lock(layer.mutex_);
        layer.framegen_owns_pacing_.store(false);
        layer.pending_framegen_quad_.reset();
        layer.SetPostProcessSourcesLocked({});
        {
            std::scoped_lock noted(layer.framegen_noted_releases_mutex_);
            layer.framegen_noted_releases_.clear();
        }
        layer.postfx_ = {};
        layer.layer_released_images_.clear();
        layer.submitted_images_.reset();
        layer.submitted_binding_ = {};
        layer.submitted_images_unavailable_ = "Vulkan images cannot be read back yet";
        FakeGpu* gpu = nullptr;
        if (with_gpu) {
            auto owned = std::make_unique<FakeGpu>();
            gpu = owned.get();
            layer.submitted_images_ = std::move(owned);
        }
        layer.tracked_swapchains_.clear();
        OpenXrLayer::SwapchainInfo color;
        color.session = kSession;
        color.width = 2000;
        color.height = 900;
        color.array_size = 2;
        color.sample_count = 1;
        color.format = kFormat;
        color.usage_flags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
        color.last_released_image_index = 1;
        color.has_last_released_image_index = true;
        layer.tracked_swapchains_[kColor] = color;
        Configure(image, enabled);
        return gpu;
    }

    // New settings, as a config reload resolves them. mutex_ held.
    static void Configure(const ImageSettings& image, bool enabled = true, bool suite = true) {
        auto& layer = Layer();
        const ResolvedRuntimeConfig previous = layer.resolved_settings_;
        layer.resolved_settings_.core.enabled = suite;
        static_cast<ImageSettings&>(layer.resolved_settings_.image) = image;
        layer.resolved_settings_.image.enabled = enabled;
        layer.UpdatePostProcessSettingsLocked(previous);
    }
    static void Reconfigure(const ImageSettings& image, bool enabled = true, bool suite = true) {
        std::scoped_lock lock(Layer().mutex_);
        Configure(image, enabled, suite);
    }

    struct Applied {
        const XrFrameEndInfo* frame{nullptr};
        OpenXrLayer::PostProcessFrame storage;
    };
    // The frame as it goes on. The storage must stay where it is.
    // As at a frame's end: the game's images' releases held while the pass
    // reads them (CaptureHoldsReleasesLocked), the pass's own released after.
    static const XrFrameEndInfo* EndFrameLocked(const XrFrameEndInfo& frame, OpenXrLayer::PostProcessFrame& storage) {
        std::vector<std::pair<OpenXrLayer::SwapchainInfo*, std::uint32_t>> held;
        for (auto& [handle, info] : Layer().tracked_swapchains_) {
            held.emplace_back(&info, info.deferred_release_count);
            info.deferred_release_count = std::max<std::uint32_t>(info.deferred_release_count, 1);
        }
        const XrFrameEndInfo* out = Layer().ApplyPostProcessLocked(&frame, storage);
        Layer().FlushHeldPostProcessReleasesLocked();
        for (const auto& [info, count] : held) info->deferred_release_count = count;
        return out;
    }
    static void Apply(const XrFrameEndInfo& frame, Applied& applied) {
        std::scoped_lock lock(Layer().mutex_);
        applied.frame = EndFrameLocked(frame, applied.storage);
    }

    // The frame handed on as the game's xrEndFrame does it: the pass
    // (CaptureAndReleaseEndFrameLocked), then the stand-in runtime's
    // xrEndFrame (which runs without the layer's lock).
    static XrResult Forward(const XrFrameEndInfo& frame) {
        std::unique_lock lock(Layer().mutex_);
        const XrFrameEndInfo* out = EndFrameLocked(frame, Layer().postfx_frame_);
        return Layer().ForwardEndFrame(kSession, out, lock);
    }

    static const XrFrameEndInfo* ApplyNothing() {
        OpenXrLayer::PostProcessFrame storage;
        std::scoped_lock lock(Layer().mutex_);
        return Layer().ApplyPostProcessLocked(nullptr, storage);
    }

    static std::string State() {
        std::scoped_lock lock(Layer().mutex_);
        return std::string(ImageStateName(Layer().ImageStateLocked()));
    }
    static std::string Reason() {
        std::scoped_lock lock(Layer().mutex_);
        return Layer().ImageReasonLocked(Layer().ImageStateLocked());
    }
    // What the status says of the sharpening; `framegen_applies`: Frame
    // Generation is giving the eyes it composes the settings.
    static std::string Sharpening(bool framegen_applies = false) {
        std::scoped_lock lock(Layer().mutex_);
        FrameGenStatus framegen;
        framegen.applies_color = framegen_applies;
        return std::string(ImageSharpeningName(Layer().ImageSharpeningLocked(Layer().ImageStateLocked(), &framegen)));
    }
    static std::string ReasonWith(bool framegen_applies) {
        std::scoped_lock lock(Layer().mutex_);
        FrameGenStatus framegen;
        framegen.applies_color = framegen_applies;
        return Layer().ImageReasonLocked(Layer().ImageStateLocked(), &framegen);
    }
    static std::string OsdModules() { return Layer().BuildOsdSnapshot().modules; }
    static bool Lookup(XrSwapchain swapchain, SubmittedSwapchainState& state) {
        std::scoped_lock lock(Layer().mutex_);
        return Layer().LookupSubmittedSwapchainLocked(swapchain, state);
    }
    static void SetFrameGenOwnsPacing(bool owns) { Layer().framegen_owns_pacing_.store(owns); }
    // The frame being ended came from the quad compose site of a session
    // Frame Generation paces, by this route (none: not from it).
    static void SetQuadRoute(std::optional<FrameGenQuadRoute> route) {
        std::scoped_lock lock(Layer().mutex_);
        Layer().pending_framegen_quad_.reset();
        if (route) {
            Layer().pending_framegen_quad_.emplace().route = *route;
        }
    }
    // The releases of a swapchain Frame Generation was told of.
    static std::uint64_t NotedReleases(XrSwapchain swapchain) {
        std::scoped_lock lock(Layer().framegen_noted_releases_mutex_);
        const auto found = Layer().framegen_noted_releases_.find(swapchain);
        return found == Layer().framegen_noted_releases_.end() ? 0 : found->second;
    }
    static void ClearNotedReleases() {
        std::scoped_lock lock(Layer().framegen_noted_releases_mutex_);
        Layer().framegen_noted_releases_.clear();
    }
    // Whether the swapchain's releases may be held back as one the runtime is
    // not shown (the pass read it last frame).
    static bool Source(XrSwapchain swapchain) { return Layer().PostProcessSource(swapchain); }
    static std::uint32_t RetireFrames() { return Layer().postfx_.retire_frames; }
    static void Release(XrSwapchain swapchain, uint32_t index) {
        std::scoped_lock lock(Layer().mutex_);
        auto& info = Layer().tracked_swapchains_.at(swapchain);
        info.last_released_image_index = index;
        info.has_last_released_image_index = true;
    }
    static void SetSamples(XrSwapchain swapchain, uint32_t samples) {
        std::scoped_lock lock(Layer().mutex_);
        Layer().tracked_swapchains_.at(swapchain).sample_count = samples;
    }
    static XrSwapchainUsageFlags SourceUsage(const XrSwapchainCreateInfo& info) {
        std::scoped_lock lock(Layer().mutex_);
        return Layer().PostProcessSourceUsageLocked(info);
    }
    static void End(bool destroy) {
        std::scoped_lock lock(Layer().mutex_);
        Layer().ResetPostProcessLocked(destroy);
    }
    static bool GaveUp() { return Layer().postfx_.gave_up; }

    // Turbo's interception of the frame calls armed, as its settings arm it
    // before the first Turbo frame; established: with a pipeline Turbo
    // answers for (its handshake asked for), which a frame that is accepted
    // while Turbo is not engaged lets go again.
    static void ArmTurbo(bool established) {
        Layer().turbo_frame_interception_required_.store(true);
        std::scoped_lock lock(Layer().turbo_mutex_);
        Layer().turbo_seq_state_ =
            established ? OpenXrLayer::TurboSequencedState::kEngaging : OpenXrLayer::TurboSequencedState::kInactive;
    }
    static void DisarmTurbo() {
        Layer().turbo_frame_interception_required_.store(false);
        Layer().turbo_runtime_error_streak_.store(0);
        std::scoped_lock lock(Layer().turbo_mutex_);
        Layer().turbo_seq_state_ = OpenXrLayer::TurboSequencedState::kInactive;
    }
    static int TurboFailures() { return Layer().turbo_runtime_error_streak_.load(); }
    static bool TurboSuspended() { return Layer().turbo_auto_suspended_.load(); }

    // A session created with this graphics binding chain, and its end.
    static void CreateSession(const void* binding_chain) {
        std::scoped_lock lock(Layer().mutex_);
        Layer().StartScreenshotsLocked(binding_chain);
    }
    static void DestroySession() {
        std::scoped_lock lock(Layer().mutex_);
        Layer().StopScreenshotsLocked();
    }
    // Whether the session's image reader was asked for, and why there is none.
    static bool ReaderAskedFor() { return Layer().submitted_binding_.tried; }
    static bool HasReader() { return Layer().submitted_images_ != nullptr; }
    static std::string ReaderUnavailable() { return Layer().submitted_images_unavailable_; }
    static void SetScreenshotBinding(bool bound) {
        std::scoped_lock lock(Layer().mutex_);
        const ResolvedRuntimeConfig previous = Layer().resolved_settings_;
        Layer().resolved_settings_.core.screenshot.bindings.clear();
        if (bound) {
            InputBinding binding;
            binding.sound.enabled = false;
            Layer().resolved_settings_.core.screenshot.bindings = {binding};
        }
        Layer().UpdatePostProcessSettingsLocked(previous);
    }
    // Logs to a file of its own.
    static void LogTo(const std::filesystem::path& path) { Layer().logger_.Initialize(path); }
    // The log so far: an error reaches the file at once, with everything
    // logged before it.
    static std::string Log() {
        static int reads = 0;
        Layer().logger_.Error("Sharpening & Color tests: log read " + std::to_string(++reads) + ".");
        std::ifstream stream(Layer().logger_.ActiveLogPath(), std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(stream), {});
    }
    // The screenshot binding (a silent one) pressed, the frame handed over.
    static void PressScreenshot(const XrFrameEndInfo& frame, const std::string& folder) {
        std::scoped_lock lock(Layer().mutex_);
        InputBinding binding;
        binding.sound.enabled = false;
        Layer().resolved_settings_.core.screenshot.bindings = {binding};
        Layer().resolved_settings_.core.screenshot.folder = folder;
        Layer().screenshot_pressed_ = binding;
        Layer().screenshot_requested_ = true;
        // The frame's releases held, as at a frame's end after a press.
        std::vector<std::pair<OpenXrLayer::SwapchainInfo*, std::uint32_t>> held;
        for (auto& [handle, info] : Layer().tracked_swapchains_) {
            held.emplace_back(&info, info.deferred_release_count);
            info.deferred_release_count = std::max<std::uint32_t>(info.deferred_release_count, 1);
        }
        Layer().UpdateScreenshotsLocked(frame, true);
        for (const auto& [info, count] : held) info->deferred_release_count = count;
    }
    static std::uint64_t Processed() { return Layer().postfx_.processed_frames; }
};

} // namespace depthxr

namespace {

using Peer = depthxr::PostProcessTestPeer;

const XrCompositionLayerProjection& Projection(const XrFrameEndInfo& frame) {
    return *reinterpret_cast<const XrCompositionLayerProjection*>(frame.layers[0]);
}

void TestNeutralDoesNothing() {
    GameFrame game;
    for (const bool enabled : {true, false}) {
        FakeGpu* gpu = Peer::Start(depthxr::ImageSettings{}, enabled);
        Peer::Applied applied;
        Peer::Apply(game.info, applied);
        Expect(applied.frame == &game.info, "A neutral or disabled module must send the game's own frame on");
        Expect(FakeRuntime::creates == 0 && gpu->begins == 0 && gpu->tracked.empty(),
               "A neutral or disabled module must make no swapchain, track nothing and draw nothing");
        Expect(Peer::State() == "off", "A neutral or disabled module must report off");
        Expect(Peer::OsdModules().find("Image") == std::string::npos, "The OSD must not list it while it does nothing");
    }
    Peer::Start(depthxr::ImageSettings{}, true);
    Expect(Peer::Reason() == "every setting is neutral", "On with nothing set, the reason must say so");
    // On in the settings, off by the suite switch.
    FakeGpu* gpu = Peer::Start(Settings(40));
    Peer::Reconfigure(Settings(40), true, false);
    Peer::Applied applied;
    Peer::Apply(game.info, applied);
    Expect(applied.frame == &game.info && gpu->begins == 0 && Peer::State() == "off",
           "The suite switch must stop the pass");
    Expect(Peer::ApplyNothing() == nullptr, "No frame stays no frame");
}

void TestApplicationWaitTimeoutKeepsTheLastReleasedImage() {
    Peer::Start(Settings(50));
    FakeRuntime::swapchains[kColor] = {};
    FakeRuntime::timeout_for = kColor;
    XrSwapchainImageAcquireInfo acquire{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    XrSwapchainImageWaitInfo wait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO, nullptr, 0};
    XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    uint32_t index = 0;
    auto& layer = Peer::Layer();
    Expect(layer.AcquireSwapchainImage(kColor, &acquire, &index) == XR_SUCCESS && index == 0 &&
               layer.WaitSwapchainImage(kColor, &wait) == XR_TIMEOUT_EXPIRED,
           "The game's acquire succeeds and its nonblocking wait times out");
    Expect(layer.ReleaseSwapchainImage(kColor, &release) == XR_ERROR_CALL_ORDER_INVALID,
           "The runtime refuses a release before a successful wait");
    depthxr::SubmittedSwapchainState state;
    Expect(Peer::NotedReleases(kColor) == 0 && Peer::Lookup(kColor, state) && state.image_index == 1,
           "An image the game could not wait for cannot replace the last release in imaging or Frame Generation");
    FakeRuntime::timeout_for = XR_NULL_HANDLE;
    Expect(layer.WaitSwapchainImage(kColor, &wait) == XR_SUCCESS &&
               layer.ReleaseSwapchainImage(kColor, &release) == XR_SUCCESS &&
               Peer::NotedReleases(kColor) == 1 && Peer::Lookup(kColor, state) && state.image_index == index,
           "A successful retry lets imaging and Frame Generation see exactly the image that was acquired");
}

void TestViewsAreRepointed() {
    FakeGpu* gpu = Peer::Start(Settings(60, 70));
    Expect(Peer::State() == "pending" && Peer::Reason() == "waiting for the game's first frame",
           "Before the first frame the state must be pending");
    GameFrame game;
    Peer::Applied applied;
    Peer::Apply(game.info, applied);
    Expect(applied.frame != nullptr && applied.frame != &game.info, "A processed frame must be a copy");
    const XrFrameEndInfo& out = *applied.frame;
    Expect(out.displayTime == game.info.displayTime && out.environmentBlendMode == game.info.environmentBlendMode &&
               out.layerCount == 2,
           "The frame's time, blend mode and layer count must be the game's");
    Expect(out.layers[1] == game.layers[1], "Every other layer must be the game's own");
    Expect(out.layers[0] != game.layers[0], "The projection layer must be the layer's copy");
    const XrCompositionLayerProjection& projection = Projection(out);
    Expect(projection.type == XR_TYPE_COMPOSITION_LAYER_PROJECTION && projection.space == kLocalSpace &&
               projection.layerFlags == game.projection.layerFlags && projection.next == game.projection.next &&
               projection.viewCount == 2,
           "The projection layer must keep its space, flags, chain and view count");
    Expect(FakeRuntime::creates == 1 && FakeRuntime::swapchains.size() == 1,
           "Both eyes of the game's one image must get one swapchain of the layer's own");
    for (uint32_t eye = 0; eye < 2; ++eye) {
        const XrCompositionLayerProjectionView& view = projection.views[eye];
        const XrCompositionLayerProjectionView& was = game.views[eye];
        Expect(view.subImage.swapchain != kColor && FakeRuntime::swapchains.count(view.subImage.swapchain) == 1,
               "A view must name the layer's swapchain");
        // The views carry depth, which stays in the game's image at the
        // game's offset: the processed image is at the same offset.
        Expect(view.subImage.imageArrayIndex == 0 &&
                   view.subImage.imageRect.offset.x == was.subImage.imageRect.offset.x &&
                   view.subImage.imageRect.offset.y == 0 && view.subImage.imageRect.extent.width == 1000 &&
                   view.subImage.imageRect.extent.height == 900,
               "A view that carries depth must name the processed image at the game's own offset");
        Expect(view.pose.position.x == was.pose.position.x && view.fov.angleLeft == was.fov.angleLeft &&
                   view.fov.angleUp == was.fov.angleUp && view.type == XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW,
               "A view must keep its pose and field of view");
        Expect(view.next == &game.depth[eye], "A view must keep its chain: the depth the game attached");
        const auto* depth = static_cast<const XrCompositionLayerDepthInfoKHR*>(view.next);
        Expect(depth->subImage.swapchain == kDepth && depth->subImage.imageRect.offset.x == static_cast<int32_t>(eye) * 1000 &&
                   depth->subImage.imageRect.extent.width == 1000 && depth->nearZ == 0.1f && depth->farZ == 100.0f,
               "The depth must be untouched, in the game's own image and rectangle");
        const XrSwapchainCreateInfo& made = FakeRuntime::swapchains.at(view.subImage.swapchain).info;
        Expect(made.width == 2000 && made.height == 900 && made.format == kFormat &&
                   made.arraySize == 1 && made.sampleCount == 1 &&
                   (made.usageFlags & XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT),
               "The layer's swapchain must reach as far as the rectangles do, in the game's format");
        const auto* depth_info = static_cast<const XrCompositionLayerDepthInfoKHR*>(view.next);
        Expect(depth_info->subImage.imageRect.offset.x == view.subImage.imageRect.offset.x &&
                   depth_info->subImage.imageRect.offset.y == view.subImage.imageRect.offset.y &&
                   depth_info->subImage.imageRect.extent.width == view.subImage.imageRect.extent.width &&
                   depth_info->subImage.imageRect.extent.height == view.subImage.imageRect.extent.height,
               "The color and the depth of a view must name the same rectangle, as the game's did");
    }
    Expect(projection.views[0].subImage.swapchain == projection.views[1].subImage.swapchain,
           "Eyes that share the game's image and carry depth must share the layer's, as wide as the game's");
    // The game's own structures are as they were.
    Expect(game.views[0].subImage.swapchain == kColor && game.views[1].subImage.imageRect.offset.x == 1000 &&
               game.projection.views == game.views && game.info.layerCount == 2,
           "The game's own frame must not be changed");

    // What the GPU was asked.
    Expect(gpu->begins == 1 && gpu->ends == 1 && gpu->draws.size() == 2, "One pass must draw both eyes");
    const depthxr::PostFxConstants constants = depthxr::MakePostFxConstants(Settings(60, 70));
    for (uint32_t eye = 0; eye < 2; ++eye) {
        const FakeGpu::Draw& draw = gpu->draws[eye];
        Expect(draw.view.swapchain == kColor && draw.view.image_index == 1 && draw.view.array_slice == 0 &&
                   draw.view.rect.offset.x == static_cast<int32_t>(eye) * 1000 && draw.view.rect.extent.width == 1000 &&
                   draw.view.format == kFormat && draw.view.view_index == eye,
               "A draw must read the eye's rectangle of the image the game released last");
        Expect(draw.target == projection.views[eye].subImage.swapchain && draw.target_image == 0 &&
                   draw.width == 2000 && draw.height == 900 && draw.format == kFormat &&
                   draw.offset_x == static_cast<int32_t>(eye) * 1000 && draw.offset_y == 0,
               "A draw must write the target, the image acquired for it, at the view's offset");
        Expect(draw.constants.sharpness == constants.sharpness && draw.constants.saturation == constants.saturation &&
                   draw.constants.contrast == 1.0f,
               "A draw must carry the settings' constants");
    }
    Expect(gpu->Tracked(kColor) && gpu->tracked.size() == 2, "The game's swapchain and the target must be tracked");
    Expect(FakeRuntime::acquires == 1 && FakeRuntime::waits == 1 && FakeRuntime::releases == 1,
           "The target's image must be acquired, waited for and released once, for both eyes");
    for (const auto& [handle, state] : FakeRuntime::swapchains) {
        Expect(!state.acquired, "No image may be left acquired");
    }
    Expect(Peer::State() == "active" && Peer::Reason() == "sharpening and color on 1000x900 per eye",
           "A processed frame must report active, with what and at which size");
    Expect(Peer::OsdModules().find("Image") != std::string::npos, "The OSD's modules row must list it");

    // A screenshot of this frame reads the processed image.
    depthxr::SubmittedSwapchainState state;
    Expect(Peer::Lookup(projection.views[1].subImage.swapchain, state) && state.width == 2000 && state.height == 900 &&
               state.format == kFormat && state.has_image && state.image_index == 0 && state.array_size == 1,
           "The processed image must be found as the frame's, with the image released into");
    Expect(Peer::Lookup(kColor, state) && state.image_index == 1, "The game's swapchain must still be found");

    // The next frame: the game's next image, the targets' next images, no new swapchain.
    Peer::Release(kColor, 2);
    Peer::Applied second;
    Peer::Apply(game.info, second);
    Expect(second.frame != &game.info && FakeRuntime::creates == 1 && gpu->draws.size() == 4 &&
               gpu->draws[2].view.image_index == 2 && gpu->draws[2].target_image == 1 &&
               gpu->draws[3].target_image == 1 && gpu->draws[3].target == gpu->draws[1].target &&
               FakeRuntime::acquires == 2 && FakeRuntime::releases == 2,
           "The next frame must reuse the swapchain, with its next image");
    Expect(Peer::Lookup(gpu->draws[3].target, state) && state.image_index == 1,
           "The newest processed image must be the one found");
    Expect(Peer::Processed() == 2, "Both frames must count as processed");
}

void TestColorOnlyAndSharpeningOnlyReasons() {
    Peer::Start(Settings(0, 80));
    GameFrame game;
    Peer::Applied applied;
    Peer::Apply(game.info, applied);
    Expect(applied.frame != &game.info && Peer::Reason() == "color on 1000x900 per eye", "Color alone must be named");
    Peer::Start(Settings(35));
    Peer::Apply(game.info, applied);
    Expect(applied.frame != &game.info && Peer::Reason() == "sharpening on 1000x900 per eye",
           "Sharpening alone must be named");
}

void TestArraySlicesAndFourViews() {
    FakeGpu* gpu = Peer::Start(Settings(50));
    GameFrame game(1000, 900, 4);
    Peer::Applied applied;
    Peer::Apply(game.info, applied);
    Expect(applied.frame != &game.info && FakeRuntime::creates == 2 && gpu->draws.size() == 4,
           "Four views in two slices, with depth, must get a target for each slice");
    Expect(gpu->draws[2].view.array_slice == 1 && gpu->draws[3].view.array_slice == 1 &&
               gpu->draws[3].view.rect.offset.x == 1000,
           "A view of an array's second slice must be read from that slice");
    const XrCompositionLayerProjection& projection = Projection(*applied.frame);
    Expect(projection.viewCount == 4 && projection.views[3].subImage.imageArrayIndex == 0 &&
               projection.views[3].next == &game.depth[3],
           "Every view must name a single-slice target and keep its chain");
    Expect(projection.views[0].subImage.swapchain == projection.views[1].subImage.swapchain &&
               projection.views[2].subImage.swapchain == projection.views[3].subImage.swapchain &&
               projection.views[0].subImage.swapchain != projection.views[2].subImage.swapchain &&
               projection.views[3].subImage.imageRect.offset.x == 1000 && FakeRuntime::acquires == 2 &&
               FakeRuntime::releases == 2,
           "The views of a slice share its target, each at its own offset; the slices do not share one");
    // Without depth every view has a target of its own size.
    gpu = Peer::Start(Settings(50));
    GameFrame plain(1000, 900, 4, false);
    Peer::Apply(plain.info, applied);
    Expect(applied.frame != &plain.info && FakeRuntime::creates == 4 && gpu->draws.size() == 4 &&
               FakeRuntime::acquires == 4 && FakeRuntime::releases == 4,
           "Four views without depth must each get a target");
}

void TestPerformanceCropRectangles() {
    // Performance Crop: the game renders smaller rectangles into the same
    // images from one session to the next, or as its render scale changes.
    FakeGpu* gpu = Peer::Start(Settings(50));
    GameFrame full(1000, 900, 2, false);
    Peer::Applied applied;
    Peer::Apply(full.info, applied);
    Expect(FakeRuntime::creates == 2 && gpu->draws[0].width == 1000, "The full-size frame must get full-size targets");
    GameFrame cropped(800, 630, 2, false);
    Peer::Applied second;
    Peer::Apply(cropped.info, second);
    Expect(second.frame != &cropped.info && FakeRuntime::creates == 2 && FakeRuntime::destroys == 0 &&
               FakeRuntime::swapchains.size() == 2,
           "Smaller rectangles must be drawn into the targets there are: no swapchain made or destroyed");
    const XrCompositionLayerProjection& projection = Projection(*second.frame);
    Expect(projection.views[1].subImage.imageRect.offset.x == 0 && projection.views[1].subImage.imageRect.offset.y == 0 &&
               projection.views[1].subImage.imageRect.extent.width == 800 &&
               projection.views[1].subImage.imageRect.extent.height == 630,
           "The views must name the cropped rectangle's size at the target's corner");
    Expect(FakeRuntime::swapchains.at(projection.views[1].subImage.swapchain).info.width == 1000 &&
               gpu->draws[3].target == gpu->draws[1].target && gpu->draws[3].view.rect.offset.x == 800 &&
               gpu->draws[3].view.rect.extent.width == 800 && gpu->draws[3].view.rect.extent.height == 630 &&
               gpu->draws[3].width == 1000 && gpu->draws[3].height == 900,
           "The draws must read the cropped rectangles and write the same, larger targets");
    Expect(Peer::Reason() == "sharpening on 800x630 per eye", "The status must name the cropped size");
    Expect(gpu->tracked.size() == 3, "The game's swapchain and both targets stay tracked");
}

void TestDynamicResolutionKeepsItsTargets() {
    // A game that changes its render size from frame to frame submits
    // rectangles of another size in the same images each time: no swapchain
    // may be made or destroyed at xrEndFrame for that.
    FakeGpu* gpu = Peer::Start(Settings(50));
    GameFrame first(700, 600, 2, false);
    Peer::Applied applied;
    Peer::Apply(first.info, applied);
    Expect(applied.frame != &first.info && FakeRuntime::creates == 2,
           "The first frame must get targets of its rectangles' size");
    for (const auto& [handle, state] : FakeRuntime::swapchains) {
        Expect(state.info.width == 700 && state.info.height == 600, "The first targets are of the first size");
    }
    // It grows: one more pair, of the size a rectangle can reach at most (an
    // eye's half of the game's 2000x900 double-wide image), once.
    GameFrame grown(760, 650, 2, false);
    Peer::Apply(grown.info, applied);
    Expect(applied.frame != &grown.info && FakeRuntime::creates == 4 && FakeRuntime::destroys == 2 &&
               FakeRuntime::swapchains.size() == 2,
           "Outgrown targets must be made again once");
    for (const auto& [handle, state] : FakeRuntime::swapchains) {
        Expect(state.info.width == 1000 && state.info.height == 900,
               "The second targets must be of the largest size an eye can have, got " +
                   std::to_string(state.info.width) + "x" + std::to_string(state.info.height));
    }
    Expect(gpu->tracked.size() == 3, "The outgrown targets must be forgotten");
    // From here on every size fits.
    const int sizes[][2] = {{1000, 900}, {640, 540}, {820, 700}, {999, 899}, {500, 450}, {1000, 900}, {760, 650}};
    for (int round = 0; round < 3; ++round) {
        for (const auto& size : sizes) {
            GameFrame frame(size[0], size[1], 2, false);
            Peer::Apply(frame.info, applied);
            Expect(applied.frame != &frame.info, "Every size must be processed");
            const XrCompositionLayerProjection& projection = Projection(*applied.frame);
            for (uint32_t eye = 0; eye < 2; ++eye) {
                const XrRect2Di& rect = projection.views[eye].subImage.imageRect;
                Expect(rect.offset.x == 0 && rect.offset.y == 0 && rect.extent.width == size[0] &&
                           rect.extent.height == size[1],
                       "Each view must name its own size at the target's corner");
                const FakeGpu::Draw& draw = gpu->draws[gpu->draws.size() - 2 + eye];
                Expect(draw.view.rect.extent.width == size[0] && draw.view.rect.offset.x == static_cast<int32_t>(eye) * size[0] &&
                           draw.target == projection.views[eye].subImage.swapchain && draw.width == 1000,
                       "Each draw must read the game's rectangle and write the kept target");
            }
        }
    }
    Expect(FakeRuntime::creates == 4 && FakeRuntime::destroys == 2,
           "A changing render size must make and destroy no swapchain: " + std::to_string(FakeRuntime::creates) +
               " made, " + std::to_string(FakeRuntime::destroys) + " destroyed");
    Expect(Peer::State() == "active" && Peer::Reason() == "sharpening on 760x650 per eye",
           "The status must name the last frame's size");
    Peer::End(true);
}

void TestFailuresForwardTheOriginal() {
    GameFrame game;
    // A wait that times out for the second eye. The waits are inside the
    // game's xrEndFrame: none may hold it up for more than a few
    // milliseconds, in a session Frame Generation paces either.
    for (const bool framegen : {false, true}) {
        Peer::Start(Settings(50));
        Peer::SetFrameGenOwnsPacing(framegen);
        Peer::Applied first;
        Peer::Apply(game.info, first);
        FakeRuntime::timeout_for = Projection(*first.frame).views[1].subImage.swapchain;
        for (int frame = 0; frame < 40; ++frame) {
            Peer::Applied timed_out;
            Peer::Apply(game.info, timed_out);
            Expect(timed_out.frame == &game.info, "Every frame whose wait times out must go on as the game's own");
        }
        Expect(FakeRuntime::waits >= 30 && FakeRuntime::longest_timeout > 0 &&
                   FakeRuntime::longest_timeout <= 5'000'000,
               std::string("A swapchain wait of the pass may take a few milliseconds at most") +
                   (framegen ? " in a session Frame Generation paces" : "") + ", was allowed " +
                   std::to_string(FakeRuntime::longest_timeout) + " ns");
        Expect(Peer::GaveUp(), "A runtime that never hands the image back must end in the pass giving up");
        Peer::SetFrameGenOwnsPacing(false);
    }
    {
        // (Without depth: a target for each eye.)
        GameFrame game(1000, 900, 2, false);
        FakeGpu* gpu = Peer::Start(Settings(50));
        Peer::Applied first;
        Peer::Apply(game.info, first);
        const XrSwapchain right = Projection(*first.frame).views[1].subImage.swapchain;
        FakeRuntime::timeout_for = right;
        const int releases = FakeRuntime::releases;
        Peer::Applied timed_out;
        Peer::Apply(game.info, timed_out);
        Expect(timed_out.frame == &game.info, "A wait that times out must send the game's own frame on");
        Expect(gpu->draws.size() == 2 && gpu->begins == 1, "Nothing may be drawn for that frame");
        const XrSwapchain left = Projection(*first.frame).views[0].subImage.swapchain;
        Expect(FakeRuntime::releases == releases && FakeRuntime::swapchains.at(right).acquired &&
                   FakeRuntime::swapchains.at(left).acquired,
               "The eye that was acquired must be kept for the next frame, not released undrawn; the timed-out one "
               "left acquired");
        Expect(Peer::State() == "pending" && Peer::Reason().find("timed out") != std::string::npos,
               "The state must say the last frame went on unprocessed, and why");
        Expect(Peer::OsdModules().find("Image") == std::string::npos, "The OSD must not list it meanwhile");
        const int acquires = FakeRuntime::acquires;
        Peer::Applied again;
        Peer::Apply(game.info, again);
        Expect(again.frame == &game.info && FakeRuntime::acquires == acquires && FakeRuntime::releases == releases,
               "While it times out, nothing is acquired again and nothing released undrawn");
        FakeRuntime::timeout_for = XR_NULL_HANDLE;
        Peer::Applied recovered;
        Peer::Apply(game.info, recovered);
        Expect(recovered.frame != &game.info && FakeRuntime::acquires == acquires && gpu->draws.size() == 4 &&
                   FakeRuntime::releases == releases + 2 && !FakeRuntime::swapchains.at(right).acquired &&
                   !FakeRuntime::swapchains.at(left).acquired && Peer::State() == "active",
               "Once the wait succeeds the frame must be processed again: the kept and the waited image drawn and "
               "released, once each");
    }
    // The pass cannot begin, a draw fails, the pass cannot end.
    // (With depth the eyes share a target, without each has its own.)
    for (int what = 0; what < 6; ++what) {
        const bool with_depth = what >= 3;
        GameFrame game(1000, 900, 2, with_depth);
        FakeGpu* gpu = Peer::Start(Settings(50));
        gpu->fail_begin = what % 3 == 0;
        gpu->fail_draw = what % 3 == 1 ? 1 : -1;
        gpu->fail_end = what % 3 == 2;
        Peer::Applied failed;
        Peer::Apply(game.info, failed);
        Expect(failed.frame == &game.info, "A pass that fails must send the game's own frame on");
        const int targets = with_depth ? 1 : 2;
        Expect(FakeRuntime::acquires == targets && FakeRuntime::releases == targets,
               "Every acquired image must be released, once");
        for (const auto& [handle, state] : FakeRuntime::swapchains) {
            Expect(!state.acquired, "No image may be left acquired after a failed pass");
        }
        Expect(Peer::State() == "pending" && !Peer::Reason().empty(), "A failed frame must leave the state pending");
        if (what % 3 == 1) {
            Expect(gpu->ends == 1, "A pass begun must be ended though a draw failed");
        }
        gpu->fail_begin = gpu->fail_end = false;
        gpu->fail_draw = -1;
        Peer::Applied recovered;
        Peer::Apply(game.info, recovered);
        Expect(recovered.frame != &game.info && Peer::State() == "active", "The next frame must be processed");
    }
    // A swapchain the runtime refuses.
    {
        FakeGpu* gpu = Peer::Start(Settings(50));
        FakeRuntime::create_result = XR_ERROR_SWAPCHAIN_FORMAT_UNSUPPORTED;
        Peer::Applied refused;
        Peer::Apply(game.info, refused);
        Expect(refused.frame == &game.info && FakeRuntime::creates == 1 && gpu->begins == 0,
               "A refused swapchain must send the game's own frame on");
        Peer::Apply(game.info, refused);
        Expect(refused.frame == &game.info && FakeRuntime::creates == 1,
               "A refused size and format must not be asked for on every frame");
    }
    // A view the layer cannot resolve, a multisampled image, too many views.
    {
        FakeGpu* gpu = Peer::Start(Settings(50));
        GameFrame unknown;
        unknown.views[1].subImage.swapchain = reinterpret_cast<XrSwapchain>(std::uintptr_t{0xbad});
        Peer::Applied applied;
        Peer::Apply(unknown.info, applied);
        Expect(applied.frame == &unknown.info && FakeRuntime::creates == 0 && gpu->begins == 0,
               "A view of an unknown swapchain must leave the whole frame as it is");
        GameFrame outside;
        outside.views[0].subImage.imageRect.extent.width = 2500;
        Peer::Apply(outside.info, applied);
        Expect(applied.frame == &outside.info && FakeRuntime::creates == 0,
               "A rectangle outside its image must leave the frame as it is");
        Peer::SetSamples(kColor, 4);
        Peer::Apply(game.info, applied);
        Expect(applied.frame == &game.info && FakeRuntime::creates == 0 &&
                   Peer::Reason().find("multisampled") != std::string::npos,
               "A multisampled image must leave the frame as it is");
        Peer::SetSamples(kColor, 1);
        GameFrame empty;
        empty.info.layerCount = 1;
        empty.info.layers = &empty.layers[1];
        Peer::Apply(empty.info, applied);
        Expect(applied.frame == &empty.info, "A frame without a projection layer must go on as it is");
    }
}

void TestGivesUpAndTriesAgainUnderNewSettings() {
    FakeGpu* gpu = Peer::Start(Settings(50));
    gpu->fail_draw = 0;
    GameFrame game;
    Peer::Applied applied;
    for (int frame = 0; frame < 30; ++frame) {
        Expect(!Peer::GaveUp(), "The pass must keep trying for 30 frames");
        Peer::Apply(game.info, applied);
        Expect(applied.frame == &game.info, "Every failed frame must be the game's own");
    }
    Expect(Peer::GaveUp() && Peer::State() == "failed" && Peer::Reason() == "the draw failed",
           "After 30 failed frames in a row the state must be failed, with the reason");
    const int begins = gpu->begins, acquires = FakeRuntime::acquires;
    Peer::Apply(game.info, applied);
    Expect(applied.frame == &game.info && gpu->begins == begins && FakeRuntime::acquires == acquires,
           "A pass that gave up must cost nothing more");
    // The same settings again (another module's change): still off.
    Peer::Reconfigure(Settings(50));
    Expect(Peer::GaveUp(), "A reload that changes nothing of its settings must not restart it");
    gpu->fail_draw = -1;
    Peer::Reconfigure(Settings(55));
    Expect(!Peer::GaveUp() && Peer::State() == "pending", "New settings must let it try again");
    Peer::Apply(game.info, applied);
    Expect(applied.frame != &game.info && Peer::State() == "active" &&
               gpu->draws.back().constants.sharpness == depthxr::MakePostFxConstants(Settings(55)).sharpness,
           "It must work again, with the new settings");
}

void TestLiveSettingsAndTeardown() {
    FakeGpu* gpu = Peer::Start(Settings(50));
    GameFrame game;
    Peer::Applied applied;
    Peer::Apply(game.info, applied);
    Expect(FakeRuntime::swapchains.size() == 1, "The target exists");
    // Changed while running: the next frame carries it, in the same targets.
    Peer::Reconfigure(Settings(20, 90));
    Peer::Apply(game.info, applied);
    Expect(applied.frame != &game.info && FakeRuntime::creates == 1 &&
               gpu->draws.back().constants.saturation == depthxr::MakePostFxConstants(Settings(20, 90)).saturation,
           "A changed setting must apply to the next frame without new swapchains");
    // Back to neutral: nothing runs, and the swapchains go once frames that
    // do not name them have been ended (never where the settings are read).
    Peer::Reconfigure(depthxr::ImageSettings{});
    Expect(FakeRuntime::swapchains.size() == 1 && FakeRuntime::destroys == 0 && Peer::RetireFrames() > 0,
           "Neutral settings must not destroy the swapchains where the settings are read");
    const int begins = gpu->begins;
    Peer::Apply(game.info, applied);
    Expect(applied.frame == &game.info && gpu->begins == begins && Peer::State() == "off",
           "Neutral settings must leave the frame alone");
    for (int frame = 0; frame < 8 && !FakeRuntime::swapchains.empty(); ++frame) {
        Peer::Apply(game.info, applied);
    }
    Expect(FakeRuntime::swapchains.empty() && FakeRuntime::destroys == 1 && gpu->tracked.size() == 1 &&
               Peer::RetireFrames() == 0,
           "A few frames later the layer's swapchains must be released");
    // On again, then the session ends.
    Peer::Reconfigure(Settings(70));
    Peer::Apply(game.info, applied);
    Expect(applied.frame != &game.info && FakeRuntime::swapchains.size() == 1, "On again, it makes them again");
    Peer::End(true);
    Expect(FakeRuntime::swapchains.empty() && FakeRuntime::destroys == 2,
           "The session's end must destroy the layer's swapchains");
    Expect(Peer::State() == "pending", "A new session starts pending under the same settings");
    // A new session after one that went without its end: nothing of the old
    // session's is destroyed in the new one.
    Peer::Apply(game.info, applied);
    const int destroys = FakeRuntime::destroys;
    Peer::End(false);
    Expect(FakeRuntime::destroys == destroys, "Handles of a session that is gone must not be destroyed");
}

// A session Frame Generation paces: the pass runs before Frame Generation
// gets the frame, whatever Frame Generation then does with it (generates from
// it or shows it as it is), so the picture is the same either way.
void TestRunsBeforeFrameGeneration(bool with_depth) {
    // With depth the eyes of the game's one image share a target (one
    // release a frame); without, each has its own.
    const int targets = with_depth ? 1 : 2;
    FakeGpu* gpu = Peer::Start(Settings(50, 80));
    Peer::SetFrameGenOwnsPacing(true);
    GameFrame game(1000, 900, 2, with_depth);
    Peer::Applied applied;
    Peer::Apply(game.info, applied);
    Expect(applied.frame != nullptr && applied.frame != &game.info && FakeRuntime::creates == targets &&
               gpu->begins == 1 && gpu->draws.size() == 2,
           "In a session Frame Generation paces, the layer's pass must run all the same");
    const XrCompositionLayerProjection& projection = Projection(*applied.frame);
    const XrSwapchain left = projection.views[0].subImage.swapchain;
    const XrSwapchain right = projection.views[1].subImage.swapchain;
    Expect(left != kColor && right != kColor && (left == right) == with_depth &&
               FakeRuntime::swapchains.count(left) == 1 && FakeRuntime::swapchains.count(right) == 1,
           "The frame Frame Generation gets must name the processed images");
    Expect(!with_depth || (projection.views[0].next == &game.depth[0] && projection.views[1].next == &game.depth[1]),
           "The depth Frame Generation reads must stay the game's");
    const depthxr::PostFxConstants wanted = depthxr::MakePostFxConstants(Settings(50, 80));
    Expect(gpu->draws[0].constants.sharpness == wanted.sharpness && gpu->draws[0].constants.sharpness > 0.0f &&
               gpu->draws[0].constants.saturation == wanted.saturation,
           "The pass must sharpen and color with Frame Generation too");
    Expect(Peer::NotedReleases(left) == 1 && Peer::NotedReleases(right) == 1 && Peer::NotedReleases(kColor) == 0,
           "Frame Generation must be told of each processed image's release, once");
    Expect(Peer::Source(kColor) && !Peer::Source(left) && !Peer::Source(right) && !Peer::Source(kDepth),
           "The game's swapchain the pass read must count as one the runtime is not shown; no other");
    Expect(Peer::State() == "active", "The state must be active with Frame Generation: " + Peer::State());
    const std::string reason = Peer::Reason();
    Expect(reason == "sharpening and color on 1000x900 per eye, before Frame Generation",
           "The reason must say the pass runs before Frame Generation: " + reason);
    Expect(Peer::OsdModules().find("Image") != std::string::npos, "The OSD must list it with Frame Generation");
    // The next frames: the same targets, one release each told.
    for (int frame = 0; frame < 3; ++frame) {
        Peer::Apply(game.info, applied);
    }
    Expect(FakeRuntime::creates == targets && gpu->draws.size() == 8 && Peer::NotedReleases(left) == 4 &&
               Peer::NotedReleases(right) == 4 && FakeRuntime::acquires == 4 * targets &&
               FakeRuntime::releases == 4 * targets,
           "Every frame must be processed into the same targets, each release told to Frame Generation");

    // A frame the pass cannot draw: it goes on as the game's, Frame
    // Generation is told of the images released undrawn (a frame it still
    // shows names their swapchains), and the game's swapchain is shown again.
    gpu->fail_draw = 1;
    Peer::Apply(game.info, applied);
    Expect(applied.frame == &game.info, "A frame the pass cannot draw must go to Frame Generation as the game's own");
    Expect(Peer::NotedReleases(left) == 5 && Peer::NotedReleases(right) == 5 && FakeRuntime::releases == 5 * targets,
           "Frame Generation must be told of the images released undrawn too");
    Expect(!Peer::Source(kColor), "A frame that goes on unprocessed shows the game's swapchain again");
    gpu->fail_draw = -1;
    Peer::Apply(game.info, applied);
    Expect(applied.frame != &game.info && Peer::Source(kColor) && Peer::State() == "active",
           "The next frame must be processed again");

    // Neutral while Frame Generation may still show frames naming the
    // targets: they stay for a while, then go.
    const int destroys = FakeRuntime::destroys;
    Peer::Reconfigure(depthxr::ImageSettings{});
    Expect(FakeRuntime::destroys == destroys && static_cast<int>(FakeRuntime::swapchains.size()) == targets &&
               Peer::RetireFrames() > 0 && Peer::State() == "off",
           "Neutral settings must keep the swapchains while Frame Generation's frames may name them");
    Peer::Apply(game.info, applied);
    Expect(applied.frame == &game.info && !Peer::Source(kColor), "Neutral settings must leave the frame alone");
    const std::uint32_t remaining = Peer::RetireFrames();
    for (std::uint32_t frame = 0; frame + 1 < remaining; ++frame) {
        Peer::Apply(game.info, applied);
    }
    Expect(FakeRuntime::destroys == destroys && Peer::RetireFrames() == 1, "They must stay until the last frame of the wait");
    Peer::Apply(game.info, applied);
    Expect(FakeRuntime::destroys == destroys + targets && FakeRuntime::swapchains.empty() &&
               Peer::RetireFrames() == 0,
           "After the wait the swapchains must go");
    // On again before the wait is over: kept and used again.
    Peer::Reconfigure(Settings(50));
    Peer::Apply(game.info, applied);
    const int creates = FakeRuntime::creates;
    Peer::Reconfigure(depthxr::ImageSettings{});
    Peer::Apply(game.info, applied);
    Peer::Reconfigure(Settings(60));
    Expect(Peer::RetireFrames() == 0, "Settings on again must stop the wait");
    Peer::Apply(game.info, applied);
    Expect(applied.frame != &game.info && FakeRuntime::creates == creates &&
               static_cast<int>(FakeRuntime::swapchains.size()) == targets,
           "On again within the wait, the same swapchains must be drawn into");
    for (std::uint32_t frame = 0; frame < 200; ++frame) {
        Peer::Apply(game.info, applied);
    }
    Expect(static_cast<int>(FakeRuntime::swapchains.size()) == targets, "Swapchains in use must never be retired");
    Peer::End(true);
    Expect(FakeRuntime::swapchains.empty() && !Peer::Source(kColor), "The session's end must destroy them");
    Peer::SetFrameGenOwnsPacing(false);
}

// Without Frame Generation nothing of the above: no release is told to it
// and no swapchain counts as a source.
void TestFrameGenerationOffIsUnchanged() {
    FakeGpu* gpu = Peer::Start(Settings(50, 80));
    GameFrame game;
    Peer::Applied applied;
    Peer::Apply(game.info, applied);
    const XrCompositionLayerProjection& projection = Projection(*applied.frame);
    Expect(applied.frame != &game.info && gpu->draws.size() == 2, "The pass runs");
    Expect(Peer::NotedReleases(projection.views[0].subImage.swapchain) == 0 &&
               Peer::NotedReleases(projection.views[1].subImage.swapchain) == 0,
           "Without Frame Generation no release is told to it");
    Expect(!Peer::Source(kColor), "Without Frame Generation no swapchain's releases are held back for the pass");
    Expect(Peer::Reason() == "sharpening and color on 1000x900 per eye",
           "Without Frame Generation the reason names none: " + Peer::Reason());
    Peer::Reconfigure(depthxr::ImageSettings{});
    Expect(FakeRuntime::swapchains.size() == 1 && Peer::RetireFrames() > 0 && Peer::RetireFrames() < 10,
           "Without Frame Generation neutral settings release the swapchains a few frames later");
}

// The settings are read on a thread of the layer's own while the game's
// thread may be inside the runtime's xrEndFrame with a frame that names the
// pass's swapchains (the frame is submitted without the layer's lock): they
// must outlive that frame, and go on the thread that ends the frames.
void TestTargetsOutliveTheFrameThatNamesThem() {
    Peer::Start(Settings(50, 80));
    GameFrame game;
    const std::thread::id frame_thread = std::this_thread::get_id();
    int named = 0, alive_during = 0, alive_after = 0;
    bool reconfigured = false;
    FakeRuntime::during_end = [&](const XrFrameEndInfo& frame) {
        const XrCompositionLayerProjection& projection = Projection(frame);
        if (projection.views[0].subImage.swapchain == kColor) return; // the game's own frame
        for (uint32_t eye = 0; eye < projection.viewCount; ++eye) {
            ++named;
            alive_during += static_cast<int>(FakeRuntime::swapchains.count(projection.views[eye].subImage.swapchain));
        }
        if (!reconfigured) {
            // The settings file changes now: read on another thread, which
            // has the layer's lock to itself while this one is in here.
            reconfigured = true;
            std::thread watcher([] { Peer::Reconfigure(depthxr::ImageSettings{}); });
            watcher.join();
        }
        // Still inside the runtime, which goes on reading the frame.
        for (uint32_t eye = 0; eye < projection.viewCount; ++eye) {
            alive_after += static_cast<int>(FakeRuntime::swapchains.count(projection.views[eye].subImage.swapchain));
        }
    };
    Expect(Peer::Forward(game.info) == XR_SUCCESS && FakeRuntime::ends == 1, "The frame is submitted");
    Expect(reconfigured && named == 2 && alive_during == 2,
           "The submitted frame names the pass's swapchains, and they exist");
    Expect(alive_after == 2 && FakeRuntime::destroys == 0,
           "Swapchains a frame inside the runtime's xrEndFrame names must not be destroyed under it");
    Expect(Peer::State() == "off", "The pass is off from the reload on");
    // The frames after go on as the game's; the swapchains go on this thread.
    for (int frame = 0; frame < 8 && !FakeRuntime::swapchains.empty(); ++frame) {
        Expect(Peer::Forward(game.info) == XR_SUCCESS, "A later frame is submitted");
    }
    Expect(FakeRuntime::swapchains.empty() && FakeRuntime::destroys == 1 && FakeRuntime::ends >= 3,
           "They go once later frames, which do not name them, were submitted");
    for (const std::thread::id& thread : FakeRuntime::destroyed_on) {
        Expect(thread == frame_thread, "They must be destroyed on the thread that ends the game's frames");
    }
    FakeRuntime::during_end = nullptr;
    Peer::End(true);
}

// A runtime that refuses the frames naming the pass's images gets the
// game's own again: the pass counts the refusals of its frames and stops.
void TestRuntimeRefusalsStopThePass() {
    FakeGpu* gpu = Peer::Start(Settings(50));
    GameFrame game;
    std::vector<bool> processed;
    FakeRuntime::during_end = [&](const XrFrameEndInfo& frame) {
        processed.push_back(Projection(frame).views[0].subImage.swapchain != kColor);
    };
    // Errors of the frame's timing or order say nothing of the images.
    for (const XrResult result : {XR_ERROR_TIME_INVALID, XR_ERROR_CALL_ORDER_INVALID, XR_ERROR_SESSION_NOT_RUNNING,
                                  XR_ERROR_TIME_INVALID, XR_ERROR_TIME_INVALID}) {
        FakeRuntime::end_result = result;
        Expect(Peer::Forward(game.info) == result, "The game gets the runtime's answer");
    }
    Expect(!Peer::GaveUp() && processed.size() == 5 && processed.back(),
           "Frames refused for their time or order must not stop the pass");
    // Refusals that a success interrupts do not add up.
    for (const XrResult result : {XR_ERROR_SWAPCHAIN_RECT_INVALID, XR_ERROR_SWAPCHAIN_RECT_INVALID, XR_SUCCESS,
                                  XR_ERROR_SWAPCHAIN_RECT_INVALID, XR_ERROR_SWAPCHAIN_RECT_INVALID}) {
        FakeRuntime::end_result = result;
        Expect(Peer::Forward(game.info) == result, "The game gets the runtime's answer");
    }
    Expect(!Peer::GaveUp() && processed.back(), "Two refusals at a time must not stop the pass");
    // A third in a row does: the next frame is the game's own.
    FakeRuntime::end_result = XR_ERROR_SWAPCHAIN_RECT_INVALID;
    Expect(Peer::Forward(game.info) == XR_ERROR_SWAPCHAIN_RECT_INVALID && processed.back(), "The third refusal");
    const int begins = gpu->begins;
    FakeRuntime::end_result = XR_SUCCESS;
    Expect(Peer::Forward(game.info) == XR_SUCCESS && !processed.back() && gpu->begins == begins,
           "After three refusals in a row the game's own frame must go to the runtime");
    Expect(Peer::GaveUp() && Peer::State() == "failed" &&
               Peer::Reason().find("the runtime refused 3 frames in a row") != std::string::npos &&
               Peer::Reason().find(std::to_string(static_cast<int>(XR_ERROR_SWAPCHAIN_RECT_INVALID))) !=
                   std::string::npos,
           "The state must be failed, with the runtime's result: " + Peer::Reason());
    // A refusal of the game's own frame is not the pass's.
    FakeRuntime::end_result = XR_ERROR_LAYER_INVALID;
    Expect(Peer::Forward(game.info) == XR_ERROR_LAYER_INVALID && !processed.back(), "The game's own frame, refused");
    FakeRuntime::end_result = XR_SUCCESS;
    // New settings try again, from zero.
    Peer::Reconfigure(Settings(60));
    Expect(!Peer::GaveUp() && Peer::Forward(game.info) == XR_SUCCESS && processed.back() && Peer::State() == "active",
           "New settings must let it try again");
    FakeRuntime::during_end = nullptr;
    Peer::End(true);
}

// The same with Turbo's interception of the frame calls armed, where the
// frame is submitted by another branch of the same function: the refusals
// are counted there too, and those counted against the pass are not Turbo's.
void TestRuntimeRefusalsStopThePassWithTurboArmed() {
    for (const bool established : {false, true}) {
        const std::string where = established ? " (Turbo's pipeline established)" : " (Turbo armed, not engaged)";
        FakeGpu* gpu = Peer::Start(Settings(50));
        GameFrame game;
        std::vector<bool> processed;
        FakeRuntime::during_end = [&](const XrFrameEndInfo& frame) {
            processed.push_back(Projection(frame).views[0].subImage.swapchain != kColor);
        };
        const auto forward = [&](XrResult result) {
            Peer::ArmTurbo(established);
            FakeRuntime::end_result = result;
            const int ends = FakeRuntime::ends;
            Expect(Peer::Forward(game.info) == result && FakeRuntime::ends == ends + 1,
                   "The frame goes to the runtime once and the game gets its answer" + where);
        };
        forward(XR_SUCCESS);
        Expect(processed.back() && Peer::TurboFailures() == 0, "The processed frame goes on" + where);
        // A refusal for the frame's time is Turbo's, and not the pass's.
        forward(XR_ERROR_TIME_INVALID);
        Expect(Peer::TurboFailures() == (established ? 1 : 0), "A refused display time is Turbo's to count" + where);
        forward(XR_SUCCESS);
        Expect(Peer::TurboFailures() == 0 && !Peer::GaveUp(), "An accepted frame ends the count" + where);
        // Refusals that a success interrupts do not add up.
        for (const XrResult result : {XR_ERROR_SWAPCHAIN_RECT_INVALID, XR_ERROR_SWAPCHAIN_RECT_INVALID, XR_SUCCESS,
                                      XR_ERROR_SWAPCHAIN_RECT_INVALID, XR_ERROR_SWAPCHAIN_RECT_INVALID}) {
            forward(result);
        }
        Expect(!Peer::GaveUp() && processed.back(), "Two refusals at a time must not stop the pass" + where);
        // A third in a row stops the pass, and none of the three was counted
        // against Turbo: it is not suspended for the pass's images.
        forward(XR_ERROR_SWAPCHAIN_RECT_INVALID);
        Expect(processed.back(), "The third refusal" + where);
        Expect(Peer::TurboFailures() == 0 && !Peer::TurboSuspended(),
               "Refusals of the pass's images must not count against Turbo" + where);
        const int begins = gpu->begins;
        forward(XR_SUCCESS);
        Expect(!processed.back() && gpu->begins == begins,
               "After three refusals in a row the game's own frame must go to the runtime" + where);
        Expect(Peer::GaveUp() && Peer::State() == "failed" &&
                   Peer::Reason().find("the runtime refused 3 frames in a row") != std::string::npos,
               "The state must be failed" + where + ": " + Peer::Reason());
        // What the runtime refuses of the game's own frame is Turbo's again.
        forward(XR_ERROR_SWAPCHAIN_RECT_INVALID);
        Expect(!processed.back() && Peer::TurboFailures() == (established ? 1 : 0),
               "A refusal of the game's own frame counts against an established Turbo" + where);
        forward(XR_SUCCESS);
        Expect(Peer::TurboFailures() == 0, "An accepted frame ends Turbo's count" + where);
        FakeRuntime::during_end = nullptr;
        Peer::DisarmTurbo();
        Peer::End(true);
    }
}

// Views that lie apart in one image of the game's, of which one keeps its
// place for its depth, are drawn into one target for that image, each at its
// own place: the pass's images are no wider than the game's (a target each
// was the game's width for the second eye and the first eye's own besides).
void TestViewsOfOneImageShareATarget() {
    const auto total_width = [] {
        std::uint32_t width = 0;
        for (const auto& [handle, state] : FakeRuntime::swapchains) width += state.info.width;
        return width;
    };
    FakeGpu* gpu = Peer::Start(Settings(50));
    Peer::Applied applied;
    // The game gives no depth at first (a loading screen): a target an eye.
    GameFrame plain(1000, 900, 2, false);
    Peer::Apply(plain.info, applied);
    Expect(applied.frame != &plain.info && FakeRuntime::swapchains.size() == 2 && total_width() == 2000,
           "Without depth each eye has a target of its own size");
    // Then depth: one target of the game's size, the eyes at their places.
    // The second eye's own target is not destroyed under a frame that may
    // still name it: it goes a few frames later.
    GameFrame game;
    Peer::Apply(game.info, applied);
    Expect(applied.frame != &game.info && FakeRuntime::swapchains.size() == 2 &&
               Projection(*applied.frame).views[0].subImage.swapchain ==
                   Projection(*applied.frame).views[1].subImage.swapchain,
           "The first frame with depth is processed into one target, the second eye's old one still there");
    for (int frame = 0; frame < 4; ++frame) {
        Peer::Apply(game.info, applied);
    }
    {
        const XrCompositionLayerProjection& projection = Projection(*applied.frame);
        const XrSwapchain target = projection.views[0].subImage.swapchain;
        Expect(target == projection.views[1].subImage.swapchain && FakeRuntime::swapchains.size() == 1 &&
                   FakeRuntime::swapchains.count(target) == 1,
               "Both eyes must name one target, and the targets from before must be gone");
        Expect(total_width() == 2000 && FakeRuntime::swapchains.at(target).info.height == 900,
               "The pass's images must be no wider than the game's double-wide image, got " +
                   std::to_string(total_width()));
        Expect(gpu->tracked.size() == 2, "Only the game's swapchain and the one target stay tracked");
        for (uint32_t eye = 0; eye < 2; ++eye) {
            const XrCompositionLayerProjectionView& view = projection.views[eye];
            const auto* depth = static_cast<const XrCompositionLayerDepthInfoKHR*>(view.next);
            Expect(depth == &game.depth[eye] &&
                       view.subImage.imageRect.offset.x == depth->subImage.imageRect.offset.x &&
                       view.subImage.imageRect.offset.y == depth->subImage.imageRect.offset.y &&
                       view.subImage.imageRect.extent.width == depth->subImage.imageRect.extent.width &&
                       view.subImage.imageRect.extent.height == depth->subImage.imageRect.extent.height &&
                       view.subImage.imageRect.offset.x == game.views[eye].subImage.imageRect.offset.x,
                   "Each eye's color and depth must name the game's own rectangle");
            const FakeGpu::Draw& draw = gpu->draws[gpu->draws.size() - 2 + eye];
            Expect(draw.target == target && draw.offset_x == static_cast<int32_t>(eye) * 1000 && draw.offset_y == 0 &&
                       draw.view.rect.offset.x == static_cast<int32_t>(eye) * 1000 && draw.width == 2000,
                   "Each eye must be drawn at its own place in the target");
        }
    }
    // One acquire, wait and release a frame for the two eyes.
    int acquires = FakeRuntime::acquires, waits = FakeRuntime::waits, releases = FakeRuntime::releases;
    const int creates = FakeRuntime::creates;
    Peer::Apply(game.info, applied);
    Expect(FakeRuntime::acquires == acquires + 1 && FakeRuntime::waits == waits + 1 &&
               FakeRuntime::releases == releases + 1 && FakeRuntime::creates == creates,
           "The shared target must be acquired, waited for and released once a frame");
    for (const auto& [handle, state] : FakeRuntime::swapchains) {
        Expect(!state.acquired, "No image may be left acquired");
    }
    // Its wait times out: the frame goes on as the game's, and the image is
    // waited for again, never acquired twice.
    FakeRuntime::timeout_for = Projection(*applied.frame).views[0].subImage.swapchain;
    acquires = FakeRuntime::acquires;
    releases = FakeRuntime::releases;
    Peer::Apply(game.info, applied);
    Peer::Apply(game.info, applied);
    Expect(applied.frame == &game.info && FakeRuntime::acquires == acquires + 1 && FakeRuntime::releases == releases,
           "A shared target whose wait times out is acquired once and not released undrawn");
    FakeRuntime::timeout_for = XR_NULL_HANDLE;
    Peer::Apply(game.info, applied);
    Expect(applied.frame != &game.info && FakeRuntime::acquires == acquires + 1 &&
               FakeRuntime::releases == releases + 1,
           "Once the wait succeeds both eyes are drawn and the image released once");

    // The eyes one over the other, only the lower one off the corner.
    gpu = Peer::Start(Settings(50));
    GameFrame rows(800, 400);
    for (uint32_t eye = 0; eye < 2; ++eye) {
        rows.views[eye].subImage.imageRect.offset = {0, static_cast<int32_t>(eye) * 400};
        rows.depth[eye].subImage.imageRect.offset = {0, static_cast<int32_t>(eye) * 400};
    }
    Peer::Apply(rows.info, applied);
    {
        const XrCompositionLayerProjection& projection = Projection(*applied.frame);
        const XrSwapchain target = projection.views[0].subImage.swapchain;
        Expect(applied.frame != &rows.info && target == projection.views[1].subImage.swapchain &&
                   FakeRuntime::swapchains.size() == 1 && FakeRuntime::swapchains.at(target).info.width == 800 &&
                   FakeRuntime::swapchains.at(target).info.height == 800 &&
                   projection.views[1].subImage.imageRect.offset.y == 400 && gpu->draws[1].offset_y == 400 &&
                   gpu->draws[0].offset_y == 0,
               "Eyes one over the other share a target that reaches as far as both");
    }

    // Only the second eye carries depth: the first is drawn at its place in
    // the same target all the same.
    gpu = Peer::Start(Settings(50));
    GameFrame half;
    half.views[0].next = nullptr;
    Peer::Apply(half.info, applied);
    {
        const XrCompositionLayerProjection& projection = Projection(*applied.frame);
        Expect(applied.frame != &half.info &&
                   projection.views[0].subImage.swapchain == projection.views[1].subImage.swapchain &&
                   FakeRuntime::swapchains.size() == 1 && total_width() == 2000 &&
                   projection.views[0].subImage.imageRect.offset.x == 0 &&
                   projection.views[1].subImage.imageRect.offset.x == 1000 && projection.views[0].next == nullptr &&
                   projection.views[1].next == &half.depth[1],
               "A view without depth beside one that keeps its place shares its target");
    }

    // Rectangles that overlap are never drawn into one image: a target each,
    // the one with depth at its place, as before.
    gpu = Peer::Start(Settings(50));
    GameFrame overlapping;
    overlapping.views[0].subImage.imageRect.offset = {500, 0};
    overlapping.depth[0].subImage.imageRect.offset = {500, 0};
    Peer::Apply(overlapping.info, applied);
    {
        const XrCompositionLayerProjection& projection = Projection(*applied.frame);
        Expect(applied.frame != &overlapping.info &&
                   projection.views[0].subImage.swapchain != projection.views[1].subImage.swapchain &&
                   FakeRuntime::swapchains.size() == 2 && FakeRuntime::acquires == 2 && FakeRuntime::releases == 2 &&
                   projection.views[0].subImage.imageRect.offset.x == 500 &&
                   projection.views[1].subImage.imageRect.offset.x == 1000,
               "Views whose rectangles overlap must keep a target each");
    }

    // Depth, then none: the shared target stays the first eye's, the second
    // gets one of its own size, and the views are at their targets' corners.
    gpu = Peer::Start(Settings(50));
    Peer::Apply(game.info, applied);
    Peer::Apply(plain.info, applied);
    {
        const XrCompositionLayerProjection& projection = Projection(*applied.frame);
        Expect(applied.frame != &plain.info &&
                   projection.views[0].subImage.swapchain != projection.views[1].subImage.swapchain &&
                   projection.views[0].subImage.imageRect.offset.x == 0 &&
                   projection.views[1].subImage.imageRect.offset.x == 0 && FakeRuntime::swapchains.size() == 2 &&
                   gpu->draws.back().offset_x == 0,
               "Without depth again each eye is at the corner of a target of its own");
    }
    Peer::End(true);
    Expect(FakeRuntime::swapchains.empty(), "The session's end must destroy every target");
}

// A view that carries depth is processed where the game had it: its depth
// stays in the game's image with the game's rectangle, and compositors with
// one viewport for a view's color and depth read both at the same offset. A
// view without depth is drawn at the corner of a target of its own size.
void TestDepthKeepsTheGamesOffsets() {
    FakeGpu* gpu = Peer::Start(Settings(50));
    Peer::Applied applied;
    // Rows too: the eyes one over the other is as good as side by side.
    GameFrame game(800, 400);
    game.views[1].subImage.imageRect.offset = {0, 400};
    game.depth[1].subImage.imageRect.offset = {0, 400};
    game.views[0].subImage.imageRect.offset = {100, 0};
    game.depth[0].subImage.imageRect.offset = {100, 0};
    Peer::Apply(game.info, applied);
    Expect(applied.frame != &game.info, "The frame is processed");
    const XrCompositionLayerProjection& projection = Projection(*applied.frame);
    for (uint32_t eye = 0; eye < 2; ++eye) {
        const XrCompositionLayerProjectionView& view = projection.views[eye];
        const auto* depth = static_cast<const XrCompositionLayerDepthInfoKHR*>(view.next);
        Expect(depth == &game.depth[eye] && depth->subImage.swapchain == kDepth, "The depth is the game's own");
        Expect(view.subImage.imageRect.offset.x == depth->subImage.imageRect.offset.x &&
                   view.subImage.imageRect.offset.y == depth->subImage.imageRect.offset.y &&
                   view.subImage.imageRect.extent.width == depth->subImage.imageRect.extent.width &&
                   view.subImage.imageRect.extent.height == depth->subImage.imageRect.extent.height,
               "Color and depth must name the same rectangle");
        const XrSwapchainCreateInfo& made = FakeRuntime::swapchains.at(view.subImage.swapchain).info;
        Expect(made.width >= static_cast<uint32_t>(view.subImage.imageRect.offset.x + 800) &&
                   made.height >= static_cast<uint32_t>(view.subImage.imageRect.offset.y + 400) &&
                   made.width <= 2000 && made.height <= 900,
               "The target must hold the rectangle at its offset, and be no larger than the game's image");
        const FakeGpu::Draw& draw = gpu->draws[eye];
        Expect(draw.offset_x == view.subImage.imageRect.offset.x && draw.offset_y == view.subImage.imageRect.offset.y &&
                   draw.view.rect.offset.x == game.views[eye].subImage.imageRect.offset.x &&
                   draw.view.rect.offset.y == game.views[eye].subImage.imageRect.offset.y,
               "The draw must write where the view names, from where the game drew");
    }
    // A render size that changes from frame to frame makes no swapchain at
    // xrEndFrame once the targets reach as far as the game's image.
    GameFrame larger;
    Peer::Apply(larger.info, applied);
    const int creates = FakeRuntime::creates;
    const int sizes[][2] = {{1000, 900}, {640, 540}, {820, 700}, {999, 899}, {500, 450}, {1000, 900}};
    for (const auto& size : sizes) {
        GameFrame frame(size[0], size[1]);
        Peer::Apply(frame.info, applied);
        const XrCompositionLayerProjection& resized = Projection(*applied.frame);
        Expect(applied.frame != &frame.info && resized.views[1].subImage.imageRect.offset.x == size[0] &&
                   resized.views[1].subImage.imageRect.extent.width == size[0] &&
                   gpu->draws.back().offset_x == size[0],
               "Each size must be processed in place");
    }
    Expect(FakeRuntime::creates == creates, "Sizes that fit must make no swapchain: " +
                                                std::to_string(FakeRuntime::creates - creates) + " made");
    // The same game without depth: the corner again.
    GameFrame plain(1000, 900, 2, false);
    Peer::Apply(plain.info, applied);
    const XrCompositionLayerProjection& cornered = Projection(*applied.frame);
    Expect(cornered.views[1].subImage.imageRect.offset.x == 0 && cornered.views[1].subImage.imageRect.offset.y == 0 &&
               gpu->draws.back().offset_x == 0 && gpu->draws.back().view.rect.offset.x == 1000,
           "A view without depth must be drawn at its target's corner");
    Peer::End(true);
}

// Quad views in a session Frame Generation paces (the compose site's route):
// the four views Frame Generation claimed to compose itself go to it as the
// game rendered them (it gives the eyes it composes the color: applied once),
// and a frame of that route the layer composed gets the color from the pass
// without the sharpening, so the two look the same.
void TestFrameGenerationQuadViews() {
    FakeGpu* gpu = Peer::Start(Settings(50, 80));
    Peer::SetFrameGenOwnsPacing(true);
    GameFrame quad(500, 450, 4);
    Peer::Applied applied;
    Peer::SetQuadRoute(depthxr::FrameGenQuadRoute::kClaimed);
    Peer::Apply(quad.info, applied);
    Expect(applied.frame == &quad.info && FakeRuntime::creates == 0 && gpu->begins == 0,
           "The four views Frame Generation composes must go to it untouched");
    Expect(Peer::State() == "framegen", "The state must say Frame Generation has the frame: " + Peer::State());
    std::string reason = Peer::Reason();
    Expect(reason == "Frame Generation composes the quad views; it is not applying the sharpening and color to them "
                     "right now" &&
               Peer::Sharpening() == "pending",
           "The reason must say Frame Generation is not giving them the settings yet: " + reason);
    reason = Peer::ReasonWith(true);
    Expect(reason == "Frame Generation applies the sharpening and color to the quad views it composes" &&
               Peer::Sharpening(true) == "on",
           "The reason and the status must say Frame Generation sharpens them: " + reason);
    Expect(Peer::OsdModules().find("Image") == std::string::npos,
           "The OSD must not list it while Frame Generation is not applying the settings");
    Expect(!Peer::Source(kColor), "A claimed frame's swapchains are Frame Generation's sources, not the pass's");

    // The same route, composed by the layer (two views by then): the whole
    // pass, as Frame Generation gives the eyes it composes.
    GameFrame composed;
    for (const depthxr::FrameGenQuadRoute route :
         {depthxr::FrameGenQuadRoute::kBusy, depthxr::FrameGenQuadRoute::kUncaptured,
          depthxr::FrameGenQuadRoute::kNotPresenting}) {
        const std::size_t draws = gpu->draws.size();
        Peer::SetQuadRoute(route);
        Peer::Apply(composed.info, applied);
        Expect(applied.frame != &composed.info && gpu->draws.size() == draws + 2,
               "A frame of that route the layer composed must be processed");
        Expect(gpu->draws.back().constants.sharpness == depthxr::MakePostFxConstants(Settings(50, 80)).sharpness &&
                   gpu->draws.back().constants.saturation == depthxr::MakePostFxConstants(Settings(50, 80)).saturation,
               "...with the sharpening and the color, as the eyes Frame Generation composes");
    }
    reason = Peer::Reason();
    Expect(Peer::State() == "active" && Peer::Sharpening() == "on" &&
               reason == "sharpening and color on 1000x900 per eye, before Frame Generation",
           "The reason must say sharpening and color: " + reason);
    // Claimed again: untouched again.
    Peer::SetQuadRoute(depthxr::FrameGenQuadRoute::kClaimed);
    const std::size_t draws = gpu->draws.size();
    Peer::Apply(quad.info, applied);
    Expect(applied.frame == &quad.info && gpu->draws.size() == draws && Peer::State() == "framegen",
           "A claimed frame after it must be left alone again");

    // Sharpening alone: the layer sharpens the frames of that route it
    // composes, and Frame Generation the ones it claims.
    Peer::Reconfigure(Settings(50));
    Peer::SetQuadRoute(depthxr::FrameGenQuadRoute::kBusy);
    Peer::Apply(composed.info, applied);
    Expect(applied.frame != &composed.info && gpu->draws.size() == draws + 2 &&
               gpu->draws.back().constants.sharpness > 0.0f,
           "Sharpening alone must sharpen a frame of that route the layer composed");
    Expect(Peer::Reason() == "sharpening on 1000x900 per eye, before Frame Generation",
           "The reason must say sharpening: " + Peer::Reason());
    Peer::SetQuadRoute(depthxr::FrameGenQuadRoute::kClaimed);
    Peer::Apply(quad.info, applied);
    Expect(Peer::State() == "framegen" && Peer::Sharpening(true) == "on" &&
               Peer::ReasonWith(true) == "Frame Generation applies the sharpening to the quad views it composes",
           "Sharpening alone must say Frame Generation applies it: " + Peer::ReasonWith(true));

    // Color alone: the status says no sharpening is asked for.
    Peer::Reconfigure(Settings(0, 80));
    Peer::Apply(quad.info, applied);
    Expect(Peer::State() == "framegen" && Peer::Sharpening(true) == "off" &&
               Peer::ReasonWith(true) == "Frame Generation applies the color to the quad views it composes",
           "Color alone must say so: " + Peer::ReasonWith(true));

    // Frame Generation stops composing them (paused, standing by): the
    // frames of that site, all the layer's now, get the whole pass at once.
    Peer::Reconfigure(Settings(50, 80));
    Peer::SetQuadRoute(depthxr::FrameGenQuadRoute::kClaimed);
    Peer::Apply(quad.info, applied);
    Peer::SetQuadRoute(depthxr::FrameGenQuadRoute::kNotPresenting);
    for (int frame = 0; frame < 3; ++frame) {
        Peer::Apply(composed.info, applied);
        Expect(applied.frame != &composed.info && gpu->draws.back().constants.sharpness > 0.0f,
               "Every frame the layer composes is sharpened, from the first after Frame Generation's");
    }
    Expect(Peer::Reason() == "sharpening and color on 1000x900 per eye, before Frame Generation",
           "The reason must say so: " + Peer::Reason());
    // A session whose pacing Frame Generation owns without ever composing
    // its quad views: never without the sharpening.
    gpu = Peer::Start(Settings(50, 80));
    Peer::SetFrameGenOwnsPacing(true);
    for (const depthxr::FrameGenQuadRoute route :
         {depthxr::FrameGenQuadRoute::kNotPresenting, depthxr::FrameGenQuadRoute::kDeclined,
          depthxr::FrameGenQuadRoute::kNotPresenting}) {
        Peer::SetQuadRoute(route);
        Peer::Apply(composed.info, applied);
        Expect(applied.frame != &composed.info && gpu->draws.back().constants.sharpness > 0.0f,
               "A frame of a site Frame Generation never composed must be sharpened");
    }

    // A frame that did not come from that site (stereo, or Frame Generation
    // not composing quad views): the whole pass.
    Peer::SetQuadRoute(std::nullopt);
    Peer::Apply(composed.info, applied);
    Expect(applied.frame != &composed.info && gpu->draws.back().constants.sharpness > 0.0f && Peer::State() == "active",
           "A frame not of that route must be sharpened");
    Peer::Reconfigure(depthxr::ImageSettings{});
    Expect(Peer::State() == "off" && Peer::Sharpening() == "off", "Neutral settings are off with Frame Generation too");
    Peer::End(true);
    Peer::SetFrameGenOwnsPacing(false);
}

void TestUnsupportedSessions() {
    // No backend for the session's graphics API (Vulkan).
    Peer::Start(Settings(50), true, false);
    GameFrame game;
    Peer::Applied applied;
    Peer::Apply(game.info, applied);
    Expect(applied.frame == &game.info && FakeRuntime::creates == 0, "Without a backend the frame goes on as it is");
    Expect(Peer::State() == "unsupported" && Peer::Reason() == "Vulkan images cannot be read back yet",
           "The state must be unsupported, with the backend's reason");
    // A backend that cannot process.
    FakeGpu* gpu = Peer::Start(Settings(50));
    gpu->supports = false;
    Peer::Apply(game.info, applied);
    Expect(applied.frame == &game.info && gpu->begins == 0 && Peer::State() == "unsupported",
           "A backend without the pass must leave the frame as it is");
}

std::size_t Count(const std::string& text, const std::string& what) {
    std::size_t found = 0;
    for (std::size_t at = text.find(what); at != std::string::npos; at = text.find(what, at + 1)) ++found;
    return found;
}

// The app refuses to save a screenshot folder that is not a full path; one
// in a file edited by hand is not used by the layer, which says so.
void TestRelativeScreenshotFolderIsNamedInTheLog() {
    const auto logs = std::filesystem::temp_directory_path() / "vectorxr-test-postfx-layer";
    std::filesystem::create_directories(logs);
    Peer::LogTo(logs / "screenshot-folder.log");
    Peer::Start(depthxr::ImageSettings{});
    GameFrame game;
    const std::string ignored = "is not a full path";
    // The stand-in GPU reads nothing back: each press is refused after its
    // folder was looked at.
    Peer::PressScreenshot(game.info, "D:\\Shots");
    Peer::PressScreenshot(game.info, "");
    Expect(Count(Peer::Log(), ignored) == 0, "A full path and no folder at all are not complained about");
    Peer::PressScreenshot(game.info, "Shots\\VR");
    std::string log = Peer::Log();
    Expect(Count(log, ignored) == 1 && log.find("\"Shots\\VR\"") != std::string::npos &&
               log.find("VectorXR in the Pictures folder") != std::string::npos,
           "A folder that is not a full path must be named in the log, with where the files go instead");
    Peer::PressScreenshot(game.info, "Shots\\VR");
    Peer::PressScreenshot(game.info, "Shots\\VR");
    Expect(Count(Peer::Log(), ignored) == 1, "The same folder is said once, not at every press");
    Peer::PressScreenshot(game.info, "..\\elsewhere");
    Expect(Count(Peer::Log(), ignored) == 2, "Another such folder is said again");
    Expect(Count(Peer::Log(), "Screenshot not taken") == 6, "Every press of this stand-in is refused, none thrown");
}

// Presses in quick succession are each taken while the ones before are being
// saved; one more than may be saved at a time is not, which the log says
// without calling it an error.
void TestScreenshotPressesInQuickSuccession() {
    const auto logs = std::filesystem::temp_directory_path() / "vectorxr-test-postfx-layer";
    std::filesystem::create_directories(logs);
    Peer::LogTo(logs / "screenshot-queue.log");
    FakeGpu* gpu = Peer::Start(depthxr::ImageSettings{});
    gpu->reads = true;
    GameFrame game;
    for (std::size_t press = 0; press < depthxr::kMaxScreenshotPresses; ++press) {
        Peer::PressScreenshot(game.info, "D:\\Shots");
    }
    std::string log = Peer::Log();
    // (The log folds lines that repeat: the presses are counted by what was read back.)
    Expect(gpu->tickets == 2 * depthxr::kMaxScreenshotPresses && Count(log, "Screenshot via") >= 1 &&
               Count(log, "Screenshot not taken") == 0,
           "Presses in quick succession must each be taken while the ones before are being saved");
    Peer::PressScreenshot(game.info, "D:\\Shots");
    log = Peer::Log();
    const std::size_t refused = log.find("Screenshot not taken");
    Expect(refused != std::string::npos && gpu->tickets == 2 * depthxr::kMaxScreenshotPresses,
           "One press more than may be saved at a time must not be taken, and must read nothing back");
    const std::size_t line_begin = log.rfind('\n', refused) == std::string::npos ? 0 : log.rfind('\n', refused) + 1;
    const std::string line = log.substr(line_begin, log.find('\n', refused) - line_begin);
    Expect(line.find("still being saved") != std::string::npos &&
               line.find(std::string("[") + depthxr::ToString(depthxr::LogLevel::Info) + "]") != std::string::npos &&
               line.find(std::string("[") + depthxr::ToString(depthxr::LogLevel::Error) + "]") == std::string::npos,
           "A press that comes too fast must be logged as information, not as an error: " + line);
    Peer::DestroySession();
}

// A session that takes no screenshot and processes no image makes no reader
// of its images: nothing of the game's device is held, nothing is asked of it.
void TestImageReaderIsMadeOnDemand() {
    const auto logs = std::filesystem::temp_directory_path() / "vectorxr-test-postfx-layer";
    std::filesystem::create_directories(logs);
    Peer::LogTo(logs / "image-reader.log");
    // A binding the reader cannot be made from says when it was asked for.
    XrGraphicsBindingD3D11KHR no_device{XR_TYPE_GRAPHICS_BINDING_D3D11_KHR};
    const std::string unavailable = "The Direct3D 11 binding has no device";
    const std::string line = "Screenshots are unavailable in this session";
    GameFrame game;
    Peer::Applied applied;

    // Nothing set up: never asked for, frame after frame.
    Peer::Start(depthxr::ImageSettings{}, false, false);
    Peer::CreateSession(&no_device);
    for (int frame = 0; frame < 5; ++frame) {
        Peer::Apply(game.info, applied);
        Expect(applied.frame == &game.info, "A session that uses neither sends the game's own frames on");
    }
    Expect(!Peer::ReaderAskedFor() && !Peer::HasReader() && Peer::ReaderUnavailable().empty() &&
               Count(Peer::Log(), line) == 0 && FakeRuntime::creates == 0,
           "With no screenshot binding and Sharpening & Color off the session's image reader must not be made");
    XrSwapchainCreateInfo info{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    info.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
    info.format = kFormat;
    info.sampleCount = 1;
    Expect(Peer::SourceUsage(info) == 0 && !Peer::ReaderAskedFor(), "A swapchain the game creates does not ask for it");
    // A screenshot binding set while the game runs: asked for then, once.
    Peer::SetScreenshotBinding(true);
    Expect(Peer::ReaderAskedFor() && Peer::ReaderUnavailable() == unavailable && Count(Peer::Log(), line) == 1,
           "A screenshot binding set while the game runs must ask for the reader: " + Peer::ReaderUnavailable());
    Peer::SetScreenshotBinding(false);
    Peer::SetScreenshotBinding(true);
    Peer::Reconfigure(Settings(40));
    Expect(Count(Peer::Log(), line) == 1, "It is asked for once in a session");
    Peer::DestroySession();
    Expect(!Peer::ReaderAskedFor() && Peer::ReaderUnavailable().empty(), "The session's end forgets its binding");
    Peer::Reconfigure(Settings(45));
    Expect(!Peer::ReaderAskedFor(), "Without a session there is nothing to make it from");

    // Sharpening & Color on for the game when the session is created: asked
    // for at once (the game's swapchains are prepared for it as they are made).
    Peer::Start(depthxr::ImageSettings{}, true, false);
    const XrBaseInStructure vulkan{XR_TYPE_GRAPHICS_BINDING_VULKAN_KHR}; // only its type is read
    Peer::CreateSession(&vulkan);
    Expect(Peer::ReaderAskedFor() && Peer::ReaderUnavailable() == "Vulkan images cannot be read back yet",
           "Sharpening & Color on, neutral or not, must ask for the reader with the session: " +
               Peer::ReaderUnavailable());
    Peer::DestroySession();

    // Turned on while the game runs.
    Peer::Start(depthxr::ImageSettings{}, false, false);
    Peer::CreateSession(&no_device);
    Expect(!Peer::ReaderAskedFor(), "Off at the session's start: not asked for");
    Peer::Reconfigure(Settings(50));
    Expect(Peer::ReaderAskedFor() && Peer::State() == "unsupported" && Peer::Reason() == unavailable,
           "Turned on while the game runs must ask for it, and say why there is none");
    Peer::DestroySession();

    // The suite switch off: neither counts.
    Peer::Start(depthxr::ImageSettings{}, false, false);
    Peer::Reconfigure(Settings(50), true, false);
    Peer::CreateSession(&no_device);
    Peer::SetScreenshotBinding(true);
    Expect(!Peer::ReaderAskedFor(), "With the suite switched off nothing asks for it");
    // A session with no graphics binding at all.
    Peer::DestroySession();
    Peer::Start(depthxr::ImageSettings{}, true, false);
    Peer::CreateSession(nullptr);
    Expect(Peer::ReaderAskedFor() && !Peer::HasReader() && !Peer::ReaderUnavailable().empty(),
           "A session without a graphics binding has no reader, with the reason");
    Peer::DestroySession();
}

void TestSourceUsage() {
    FakeGpu* gpu = Peer::Start(Settings(50));
    XrSwapchainCreateInfo info{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    info.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
    info.format = kFormat;
    info.sampleCount = 1;
    info.width = 2000;
    info.height = 900;
    info.arraySize = 1;
    info.faceCount = 1;
    info.mipCount = 1;
    Expect(Peer::SourceUsage(info) == XR_SWAPCHAIN_USAGE_SAMPLED_BIT,
           "A game's color swapchain must get sampled usage while the module is on");
    info.usageFlags |= XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
    Expect(Peer::SourceUsage(info) == 0, "A swapchain that is sampled already needs nothing");
    info.usageFlags = XR_SWAPCHAIN_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    info.format = kDepthFormat;
    Expect(Peer::SourceUsage(info) == 0, "A depth swapchain must be left alone");
    info.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
    info.format = kFormat;
    info.sampleCount = 4;
    Expect(Peer::SourceUsage(info) == 0, "A multisampled swapchain must be left alone");
    info.sampleCount = 1;
    gpu->preferred = 0;
    Expect(Peer::SourceUsage(info) == 0, "A backend that needs no usage adds none");
    gpu->preferred = XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
    Peer::SetFrameGenOwnsPacing(true);
    Expect(Peer::SourceUsage(info) == XR_SWAPCHAIN_USAGE_SAMPLED_BIT,
           "A session Frame Generation paces is processed too: its swapchains get the usage");
    Peer::SetFrameGenOwnsPacing(false);
    // On with neutral settings: the sliders are live, so the usage is there for them.
    Peer::Reconfigure(depthxr::ImageSettings{});
    Expect(Peer::SourceUsage(info) == XR_SWAPCHAIN_USAGE_SAMPLED_BIT, "On but neutral still prepares the swapchain");
    Peer::Reconfigure(Settings(50), false);
    Expect(Peer::SourceUsage(info) == 0, "The module off adds nothing");
    Peer::Reconfigure(Settings(50), true, false);
    Expect(Peer::SourceUsage(info) == 0, "The suite off adds nothing");
}

} // namespace

int main() {
    try {
        TestNeutralDoesNothing();
        TestApplicationWaitTimeoutKeepsTheLastReleasedImage();
        TestViewsAreRepointed();
        TestColorOnlyAndSharpeningOnlyReasons();
        TestArraySlicesAndFourViews();
        TestPerformanceCropRectangles();
        TestDynamicResolutionKeepsItsTargets();
        TestFailuresForwardTheOriginal();
        TestGivesUpAndTriesAgainUnderNewSettings();
        TestLiveSettingsAndTeardown();
        TestRunsBeforeFrameGeneration(true);
        TestRunsBeforeFrameGeneration(false);
        TestFrameGenerationOffIsUnchanged();
        TestTargetsOutliveTheFrameThatNamesThem();
        TestRuntimeRefusalsStopThePass();
        TestRuntimeRefusalsStopThePassWithTurboArmed();
        TestViewsOfOneImageShareATarget();
        TestDepthKeepsTheGamesOffsets();
        TestFrameGenerationQuadViews();
        TestUnsupportedSessions();
        TestSourceUsage();
        TestRelativeScreenshotFolderIsNamedInTheLog();
        TestScreenshotPressesInQuickSuccession();
        TestImageReaderIsMadeOnDemand();
    } catch (const std::exception& error) {
        std::cerr << "depthxr_postfx_layer_tests failed after " << checks << " checks: " << error.what() << '\n';
        return 1;
    }
    std::cout << "depthxr_postfx_layer_tests passed (" << checks << " checks)\n";
    return 0;
}
