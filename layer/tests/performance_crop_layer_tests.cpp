// Performance Crop through the real layer entry points, against a stand-in
// runtime: the view sizes xrEnumerateViewConfigurationViews recommends, the
// FOVs xrLocateViews returns, fovMutable gating, VectorXR Quadviews (the
// quad views the layer invents are cropped with the eyes they are made from;
// the runtime's own keep the crop off) and conflicting
// layers keeping it off, the status the app reads, the visibility mask, and
// Depth Anchor's submission restore removing only Depth's delta. And the
// crop's fill: where its layer goes in the frames the runtime gets (first,
// the game's layers after it untouched, the OSD last), from the game's thread
// and from Frame Generation's, and what turns it on and off.
#include "depthxr/openxr_layer.h"
#include "depthxr/crop_fill_renderer.h"
#include "depthxr/osd_graphics.h"
#include "depthxr/performance_crop.h"
#include "depthxr/settings_resolver.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <deque>
#include <filesystem>
#include <functional>
#include <mutex>
#include <thread>
#include <fstream>
#include <iostream>
#include <iterator>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

#include "depthxr/framegen_plan.h"

namespace {

const XrSession kSession = reinterpret_cast<XrSession>(std::uintptr_t{0x51});
const XrInstance kInstance = reinterpret_cast<XrInstance>(std::uintptr_t{0x61});
const XrSpace kViewSpace = reinterpret_cast<XrSpace>(std::uintptr_t{1});
const XrSpace kLocalSpace = reinterpret_cast<XrSpace>(std::uintptr_t{2});
constexpr XrSystemId kSystem = 7;

void Expect(bool condition, const std::string& message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

// The runtime's eyes: asymmetric, canted-style FOVs, mirrored between eyes.
const XrFovf kRuntimeFov[2] = {{-0.95f, 0.80f, 0.85f, -0.90f}, {-0.80f, 0.95f, 0.85f, -0.90f}};
const XrVector3f kEyePosition[2] = {{-0.032f, 1.6f, 0.0f}, {0.032f, 1.6f, 0.0f}};

struct FakeRuntime {
    inline static std::optional<bool> fov_mutable = true;
    inline static int properties_calls = 0;
    // Before its first head pose: no valid flag, and (PimaxXR) the views left
    // as the application gave them.
    inline static bool pose_valid = true;
    inline static bool writes_views_without_pose = true;
    inline static uint32_t recommended_width = 4000;

    static XrResult XRAPI_CALL GetViewConfigurationProperties(XrInstance, XrSystemId, XrViewConfigurationType type,
                                                             XrViewConfigurationProperties* properties) {
        ++properties_calls;
        if (!fov_mutable.has_value()) {
            return XR_ERROR_RUNTIME_FAILURE;
        }
        properties->viewConfigurationType = type;
        properties->fovMutable = *fov_mutable ? XR_TRUE : XR_FALSE;
        return XR_SUCCESS;
    }

    static XrResult XRAPI_CALL EnumerateViews(XrInstance, XrSystemId, XrViewConfigurationType, uint32_t capacity,
                                              uint32_t* count, XrViewConfigurationView* views) {
        *count = 2;
        if (!views || capacity < 2) {
            return XR_SUCCESS;
        }
        for (uint32_t i = 0; i < 2; ++i) {
            views[i].recommendedImageRectWidth = recommended_width;
            views[i].recommendedImageRectHeight = 3600;
            views[i].maxImageRectWidth = 8192;
            views[i].maxImageRectHeight = 8192;
            views[i].recommendedSwapchainSampleCount = 1;
            views[i].maxSwapchainSampleCount = 4;
        }
        return XR_SUCCESS;
    }

    static XrResult XRAPI_CALL LocateViews(XrSession, const XrViewLocateInfo*, XrViewState* state, uint32_t capacity,
                                           uint32_t* count, XrView* views) {
        *count = 2;
        if (state) {
            state->viewStateFlags = pose_valid ? XR_VIEW_STATE_ORIENTATION_VALID_BIT |
                                                     XR_VIEW_STATE_POSITION_VALID_BIT |
                                                     XR_VIEW_STATE_ORIENTATION_TRACKED_BIT |
                                                     XR_VIEW_STATE_POSITION_TRACKED_BIT
                                               : 0;
        }
        if (!views || capacity < 2 || (!pose_valid && !writes_views_without_pose)) {
            return XR_SUCCESS;
        }
        for (uint32_t eye = 0; eye < 2; ++eye) {
            views[eye].pose = {{0.0f, 0.0f, 0.0f, 1.0f}, kEyePosition[eye]};
            views[eye].fov = kRuntimeFov[eye];
        }
        return XR_SUCCESS;
    }

    inline static const XrVector2f mask_vertices[4] = {{-1.2f, -1.1f}, {1.2f, -1.1f}, {1.2f, 1.1f}, {-1.2f, 1.1f}};
    static XrResult XRAPI_CALL VisibilityMask(XrSession, XrViewConfigurationType, uint32_t, XrVisibilityMaskTypeKHR,
                                              XrVisibilityMaskKHR* mask) {
        mask->vertexCountOutput = 4;
        mask->indexCountOutput = 0;
        if (mask->vertexCapacityInput >= 4 && mask->vertices) {
            for (uint32_t i = 0; i < 4; ++i) {
                mask->vertices[i] = mask_vertices[i];
            }
        }
        return XR_SUCCESS;
    }
};

double Tan(float angle) { return std::tan(static_cast<double>(angle)); }

// The runtime's FOV for `eye` cropped by `settings`, in tangent space.
depthxr::ViewFov ExpectedCrop(const depthxr::CropSettings& settings, uint32_t eye) {
    const XrFovf& fov = kRuntimeFov[eye];
    return depthxr::CropViewFov({fov.angleLeft, fov.angleRight, fov.angleUp, fov.angleDown},
                                depthxr::CropFractionsForEye(settings, eye));
}

void ExpectFov(const XrFovf& actual, const depthxr::ViewFov& expected, const std::string& message) {
    constexpr double kTolerance = 2e-6; // XrFovf is float
    Expect(std::abs(Tan(actual.angleLeft) - std::tan(expected.angle_left)) < kTolerance &&
               std::abs(Tan(actual.angleRight) - std::tan(expected.angle_right)) < kTolerance &&
               std::abs(Tan(actual.angleUp) - std::tan(expected.angle_up)) < kTolerance &&
               std::abs(Tan(actual.angleDown) - std::tan(expected.angle_down)) < kTolerance,
           message);
}

depthxr::CropSettings Edges(double top, double bottom, double outer, double inner) {
    depthxr::CropSettings settings;
    settings.top = top;
    settings.bottom = bottom;
    settings.outer = outer;
    settings.inner = inner;
    return settings;
}

// ---- Performance Crop's fill: the frames the runtime gets ----

const XrSwapchain kGameEyes = reinterpret_cast<XrSwapchain>(std::uintptr_t{0x901});
const XrSwapchain kGameDepth = reinterpret_cast<XrSwapchain>(std::uintptr_t{0x902});
const XrSwapchain kGameQuad = reinterpret_cast<XrSwapchain>(std::uintptr_t{0x903});
const XrSpace kFillSpace = reinterpret_cast<XrSpace>(std::uintptr_t{0x77});
constexpr std::int64_t kSrgb = 29; // DXGI_FORMAT_R8G8B8A8_UNORM_SRGB
constexpr int kFillEye = 48;

// What the stand-in runtime's xrEndFrame was given.
struct EndedFrame {
    XrTime time{0};
    XrEnvironmentBlendMode blend{};
    std::vector<const XrCompositionLayerBaseHeader*> layers;
    // The first layer, if it is a projection, and its two views.
    bool first_is_projection{false};
    XrCompositionLayerProjection first{};
    XrCompositionLayerProjectionView first_views[2]{};
    // VectorXR's fill (the projection whose views name the fill's
    // swapchain): where it is in the frame (-1: not in it), and its views.
    int fill_index{-1};
    XrCompositionLayerProjection fill{};
    XrCompositionLayerProjectionView fill_views[2]{};
    XrStructureType last_type{XR_TYPE_UNKNOWN};
    XrCompositionLayerFlags last_flags{0};
    std::thread::id thread;
};

struct FrameRuntime {
    inline static std::mutex mutex;
    inline static std::vector<EndedFrame> ended;
    inline static XrResult end_result = XR_SUCCESS;
    // Answers to the next calls, in order, before `end_result` again.
    inline static std::deque<XrResult> end_results;
    inline static std::vector<XrSwapchainCreateInfo> created;
    inline static int destroyed = 0, acquires = 0, releases = 0;
    // Swapchain handles count up from here: a fill's or the OSD's is 0x1000 + its index in `created`.
    static void Reset() {
        std::scoped_lock lock(mutex);
        ended.clear();
        end_result = XR_SUCCESS;
        end_results.clear();
        created.clear();
        destroyed = acquires = releases = 0;
    }
    static XrResult XRAPI_CALL EndFrame(XrSession, const XrFrameEndInfo* info) {
        EndedFrame frame;
        frame.time = info->displayTime;
        frame.blend = info->environmentBlendMode;
        frame.layers.assign(info->layers, info->layers + info->layerCount);
        frame.thread = std::this_thread::get_id();
        if (info->layerCount) {
            const XrCompositionLayerBaseHeader* first = info->layers[0];
            if (first->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION) {
                frame.first_is_projection = true;
                frame.first = *reinterpret_cast<const XrCompositionLayerProjection*>(first);
                for (uint32_t i = 0; i < 2 && i < frame.first.viewCount; ++i) {
                    frame.first_views[i] = frame.first.views[i];
                }
            }
            frame.last_type = info->layers[info->layerCount - 1]->type;
            frame.last_flags = info->layers[info->layerCount - 1]->layerFlags;
        }
        std::scoped_lock lock(mutex);
        const XrSwapchain fill_swapchain = FillSwapchainLocked();
        for (uint32_t i = 0; i < info->layerCount && fill_swapchain != XR_NULL_HANDLE; ++i) {
            if (info->layers[i]->type != XR_TYPE_COMPOSITION_LAYER_PROJECTION) continue;
            const auto* projection = reinterpret_cast<const XrCompositionLayerProjection*>(info->layers[i]);
            if (projection->viewCount == 2 && projection->views[0].subImage.swapchain == fill_swapchain) {
                frame.fill_index = static_cast<int>(i);
                frame.fill = *projection;
                frame.fill_views[0] = projection->views[0];
                frame.fill_views[1] = projection->views[1];
            }
        }
        ended.push_back(std::move(frame));
        if (!end_results.empty()) {
            const XrResult result = end_results.front();
            end_results.pop_front();
            return result;
        }
        return end_result;
    }
    static XrResult XRAPI_PTR Formats(XrSession, uint32_t capacity, uint32_t* count, int64_t* formats) {
        *count = 1;
        if (capacity) {
            formats[0] = kSrgb;
        }
        return XR_SUCCESS;
    }
    static XrResult XRAPI_PTR Create(XrSession, const XrSwapchainCreateInfo* info, XrSwapchain* swapchain) {
        std::scoped_lock lock(mutex);
        created.push_back(*info);
        *swapchain = reinterpret_cast<XrSwapchain>(std::uintptr_t{0x1000} + created.size() - 1);
        return XR_SUCCESS;
    }
    static XrResult XRAPI_PTR Images(XrSwapchain, uint32_t, uint32_t* count, XrSwapchainImageBaseHeader*) {
        *count = 3;
        return XR_SUCCESS;
    }
    static XrResult XRAPI_PTR Acquire(XrSwapchain, const XrSwapchainImageAcquireInfo*, uint32_t* index) {
        std::scoped_lock lock(mutex);
        *index = static_cast<uint32_t>(acquires++ % 3);
        return XR_SUCCESS;
    }
    static XrResult XRAPI_PTR Wait(XrSwapchain, const XrSwapchainImageWaitInfo*) { return XR_SUCCESS; }
    static XrResult XRAPI_PTR Release(XrSwapchain, const XrSwapchainImageReleaseInfo*) {
        std::scoped_lock lock(mutex);
        ++releases;
        return XR_SUCCESS;
    }
    static XrResult XRAPI_PTR Destroy(XrSwapchain) {
        std::scoped_lock lock(mutex);
        ++destroyed;
        return XR_SUCCESS;
    }
    static XrResult XRAPI_PTR Space(XrSession, const XrReferenceSpaceCreateInfo*, XrSpace* space) {
        *space = kFillSpace;
        return XR_SUCCESS;
    }
    static XrResult XRAPI_PTR DestroySpace(XrSpace) { return XR_SUCCESS; }
    static std::vector<EndedFrame> Ended() {
        std::scoped_lock lock(mutex);
        return ended;
    }
    // The fill's swapchain: both eyes' pictures side by side.
    static XrSwapchain FillSwapchain() {
        std::scoped_lock lock(mutex);
        return FillSwapchainLocked();
    }
    static XrSwapchain FillSwapchainLocked() {
        for (std::size_t i = 0; i < created.size(); ++i) {
            if (created[i].width == 2 * kFillEye && created[i].height == kFillEye) {
                return reinterpret_cast<XrSwapchain>(std::uintptr_t{0x1000} + i);
            }
        }
        return XR_NULL_HANDLE;
    }
};

// The upload path stood in for the fill and the OSD: no graphics device.
class StandInGraphics final : public depthxr::OsdGraphics {
  public:
    inline static std::atomic<int> fill_uploads{0}, osd_uploads{0};
    const char* Name() const override { return "Stand-in"; }
    std::vector<std::int64_t> Formats() const override { return {kSrgb}; }
    bool Rgba(std::int64_t) const override { return true; }
    bool Images(XrSwapchain, const depthxr::OsdDispatch&, std::string&) override { return true; }
    depthxr::OsdUpload Upload(std::uint32_t, const depthxr::OsdBitmap&, std::string&) override {
        ++osd_uploads;
        return depthxr::OsdUpload::Complete;
    }
    depthxr::OsdUpload UploadRows(std::uint32_t, const std::uint32_t*, int, std::string&) override {
        ++fill_uploads;
        return depthxr::OsdUpload::Complete;
    }
    void Reset() override {}
};

// The game's frame as it reaches the runtime's side of the layer: a cropped
// stereo projection with depth chained to its views, and a quad (a
// kneeboard) after it. Frame Generation's frames have the same shape, from
// swapchains of its own.
struct GameFrame {
    XrCompositionLayerDepthInfoKHR depth[2]{};
    XrCompositionLayerProjectionView views[2]{};
    XrCompositionLayerProjection projection{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    XrCompositionLayerQuad quad{XR_TYPE_COMPOSITION_LAYER_QUAD};
    const XrCompositionLayerBaseHeader* layers[2]{};
    XrFrameEndInfo info{XR_TYPE_FRAME_END_INFO};

    GameFrame(XrTime time, const XrFovf fovs[2], XrSwapchain eyes = kGameEyes) {
        for (uint32_t i = 0; i < 2; ++i) {
            depth[i].type = XR_TYPE_COMPOSITION_LAYER_DEPTH_INFO_KHR;
            depth[i].subImage.swapchain = kGameDepth;
            depth[i].subImage.imageRect = {{static_cast<int32_t>(i) * 3200, 0}, {3200, 2520}};
            depth[i].minDepth = 0.0f;
            depth[i].maxDepth = 1.0f;
            depth[i].nearZ = 0.1f;
            depth[i].farZ = 100.0f;
            views[i].type = XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW;
            views[i].next = &depth[i];
            views[i].pose = {{0.0f, 0.0f, 0.0f, 1.0f}, kEyePosition[i]};
            views[i].fov = fovs[i];
            views[i].subImage.swapchain = eyes;
            views[i].subImage.imageRect = {{static_cast<int32_t>(i) * 3200, 0}, {3200, 2520}};
        }
        projection.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT; // a game's own business
        projection.space = kLocalSpace;
        projection.viewCount = 2;
        projection.views = views;
        quad.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
        quad.space = kLocalSpace;
        quad.subImage.swapchain = kGameQuad;
        quad.subImage.imageRect = {{0, 0}, {1024, 512}};
        quad.pose = {{0.0f, 0.0f, 0.0f, 1.0f}, {0.4f, 1.2f, -0.8f}};
        quad.size = {0.4f, 0.2f};
        layers[0] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&projection);
        layers[1] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&quad);
        info.displayTime = time;
        info.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
        info.layerCount = 2;
        info.layers = layers;
    }
    GameFrame(const GameFrame&) = delete;
    GameFrame& operator=(const GameFrame&) = delete;

    // Everything the game handed over, byte for byte.
    std::vector<unsigned char> Bytes() const {
        std::vector<unsigned char> bytes;
        const auto add = [&](const void* data, std::size_t size) {
            const auto* begin = static_cast<const unsigned char*>(data);
            bytes.insert(bytes.end(), begin, begin + size);
        };
        add(&info, sizeof(info));
        add(layers, sizeof(layers));
        add(&projection, sizeof(projection));
        add(views, sizeof(views));
        add(depth, sizeof(depth));
        add(&quad, sizeof(quad));
        return bytes;
    }
};

} // namespace

namespace depthxr {

class PerformanceCropTestPeer {
public:
    static OpenXrLayer& Layer() { return OpenXrLayer::Instance(); }

    // A fresh instance with crop resolved as given; nothing decided yet.
    // Quad-Views-Foveated: where it is, whether it works on the game (its
    // version and the game's graphics API say) and whether its settings may
    // override the field of view.
    static void Start(const CropSettings& crop, bool crop_enabled = true, std::optional<bool> fov_mutable = true,
                      const std::string& fov_crop_layer = "absent", const std::string& toolkit = "absent",
                      const std::string& quad_views_foveated = "absent", bool quad_views_foveated_works = true,
                      bool quad_views_foveated_fov_override = true) {
        auto& layer = Layer();
        layer.ResetInstanceState();
        layer.ResetSessionState();
        layer.ResetPivotActivationState();
        layer.config_ = {};
        layer.has_loaded_config_ = true;
        layer.active_session_ = kSession;
        layer.resolved_settings_ = {};
        layer.resolved_settings_.core.enabled = true;
        static_cast<CropSettings&>(layer.resolved_settings_.crop) = crop;
        layer.resolved_settings_.crop.enabled = crop_enabled;
        layer.resolved_settings_.crop.profile_name = "Test";
        layer.resolved_settings_generation_ = layer.config_generation_;
        layer.resolved_settings_session_ = layer.active_session_;
        layer.tracked_view_spaces_ = {kViewSpace};
        layer.tracked_local_spaces_ = {kLocalSpace};
        layer.internal_view_space_ = kViewSpace;
        layer.next_get_view_configuration_properties_ = &FakeRuntime::GetViewConfigurationProperties;
        layer.next_enumerate_view_configuration_views_ = &FakeRuntime::EnumerateViews;
        layer.next_locate_views_ = &FakeRuntime::LocateViews;
        layer.next_get_visibility_mask_khr_ = &FakeRuntime::VisibilityMask;
        layer.has_active_primary_view_configuration_ = false;
        std::scoped_lock lock(layer.mutex_);
        layer.ResetPerformanceCropLocked(fov_crop_layer, toolkit, quad_views_foveated, quad_views_foveated_works,
                                         quad_views_foveated_fov_override);
        FakeRuntime::fov_mutable = fov_mutable;
        FakeRuntime::properties_calls = 0;
        FakeRuntime::pose_valid = true;
        FakeRuntime::writes_views_without_pose = true;
        FakeRuntime::recommended_width = 4000;
    }

    // Logs to a file of its own.
    static void LogTo(const std::filesystem::path& path) { Layer().logger_.Initialize(path); }
    // The log so far: an error reaches the file at once, with everything
    // logged before it.
    static std::string Log() {
        static int reads = 0;
        Layer().logger_.Error("Performance Crop tests: log read " + std::to_string(++reads) + ".");
        std::ifstream stream(Layer().logger_.ActiveLogPath(), std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(stream), {});
    }

    static ResolvedRuntimeConfig& Settings() { return Layer().resolved_settings_; }

    static XrViewConfigurationProperties AppProperties() {
        XrViewConfigurationProperties properties{XR_TYPE_VIEW_CONFIGURATION_PROPERTIES};
        Expect(Layer().GetViewConfigurationProperties(kInstance, kSystem, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO,
                                                      &properties) == XR_SUCCESS,
               "xrGetViewConfigurationProperties must succeed");
        return properties;
    }

    static std::vector<XrViewConfigurationView> Enumerate() {
        uint32_t count = 0;
        Expect(Layer().EnumerateViewConfigurationViews(kInstance, kSystem, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 0,
                                                       &count, nullptr) == XR_SUCCESS &&
                   count == 2,
               "The view count query must succeed");
        std::vector<XrViewConfigurationView> views(count, {XR_TYPE_VIEW_CONFIGURATION_VIEW});
        Expect(Layer().EnumerateViewConfigurationViews(kInstance, kSystem, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO,
                                                       count, &count, views.data()) == XR_SUCCESS,
               "xrEnumerateViewConfigurationViews must succeed");
        return views;
    }

    static std::vector<XrView> Locate(XrTime time) {
        std::vector<XrView> views(2, {XR_TYPE_VIEW});
        LocateInto(time, views);
        return views;
    }

    // Into the application's own array, as a game that reuses one does.
    static void LocateInto(XrTime time, std::vector<XrView>& views) {
        XrViewLocateInfo info{XR_TYPE_VIEW_LOCATE_INFO};
        info.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
        info.displayTime = time;
        info.space = kLocalSpace;
        XrViewState state{XR_TYPE_VIEW_STATE};
        uint32_t count = 0;
        Expect(Layer().LocateViews(kSession, &info, &state, 2, &count, views.data()) == XR_SUCCESS && count == 2,
               "xrLocateViews must succeed");
    }

    static void Swapchain(uint32_t width, uint32_t height) {
        XrSwapchainCreateInfo info{XR_TYPE_SWAPCHAIN_CREATE_INFO};
        info.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
        info.width = width;
        info.height = height;
        info.faceCount = 1;
        info.arraySize = 1;
        info.mipCount = 1;
        info.sampleCount = 1;
        std::scoped_lock lock(Layer().mutex_);
        Layer().NotePerformanceCropSwapchainLocked(info);
    }

    static std::string State() {
        std::scoped_lock lock(Layer().mutex_);
        return std::string(CropStateName(Layer().PerformanceCropStateLocked()));
    }

    static std::string Reason() {
        std::scoped_lock lock(Layer().mutex_);
        return Layer().PerformanceCropReasonLocked(Layer().PerformanceCropStateLocked());
    }

    static std::string OsdModules() { return Layer().BuildOsdSnapshot().modules; }

    // The session began with this primary view configuration.
    static void BeginWith(XrViewConfigurationType type) {
        std::scoped_lock lock(Layer().mutex_);
        Layer().has_active_primary_view_configuration_ = true;
        Layer().active_primary_view_configuration_type_ = type;
        Layer().JudgeHeldPerformanceCropSwapchainsLocked();
    }

    // The game with Quadviews on enabled XR_KHR_D3D12_enable, not
    // XR_KHR_D3D11_enable.
    static inline bool quad_game_is_d3d12 = false;

    // VectorXR Quadviews on for the game, a Direct3D 11 or 12 one: the layer
    // invents the four views from the runtime's two (`native`: the runtime
    // has quad views of its own instead).
    static void UseQuadViews(const QuadViewsSettings& settings, bool native = false) {
        auto& layer = Layer();
        static_cast<QuadViewsSettings&>(layer.resolved_settings_.quadviews) = settings;
        layer.resolved_settings_.quadviews.enabled = true;
        layer.application_can_select_quad_views_ = true;
        layer.d3d11_graphics_extension_requested_ = !quad_game_is_d3d12;
        layer.d3d12_graphics_extension_requested_ = quad_game_is_d3d12;
        layer.varjo_compatible_quadviews_active_ = native;
    }

    static std::vector<XrViewConfigurationView> EnumerateQuad() {
        uint32_t count = 0;
        Expect(Layer().EnumerateViewConfigurationViews(kInstance, kSystem, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_QUAD_VARJO,
                                                       0, &count, nullptr) == XR_SUCCESS &&
                   count == 4,
               "The quad view count query must succeed");
        std::vector<XrViewConfigurationView> views(count, {XR_TYPE_VIEW_CONFIGURATION_VIEW});
        Expect(Layer().EnumerateViewConfigurationViews(kInstance, kSystem, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_QUAD_VARJO,
                                                       count, &count, views.data()) == XR_SUCCESS &&
                   count == 4,
               "xrEnumerateViewConfigurationViews must give the four views");
        return views;
    }

    static std::vector<XrView> LocateQuad(XrTime time) {
        std::vector<XrView> views(4, {XR_TYPE_VIEW});
        XrViewLocateInfo info{XR_TYPE_VIEW_LOCATE_INFO};
        info.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_QUAD_VARJO;
        info.displayTime = time;
        info.space = kLocalSpace;
        XrViewState state{XR_TYPE_VIEW_STATE};
        uint32_t count = 0;
        Expect(Layer().LocateViews(kSession, &info, &state, 4, &count, views.data()) == XR_SUCCESS && count == 4,
               "xrLocateViews must give the four views");
        return views;
    }

    // The size each eye's canvas is made from (times the focus density).
    static std::pair<uint32_t, uint32_t> QuadCanvasBase() {
        std::scoped_lock lock(Layer().mutex_);
        return {Layer().cached_quadviews_stereo_recommended_width_, Layer().cached_quadviews_stereo_recommended_height_};
    }

    // The game's first quad-view frame, with peripheral views of this size.
    static void SubmitQuadPeripheral(uint32_t width, uint32_t height) {
        std::scoped_lock lock(Layer().mutex_);
        Layer().NotePerformanceCropQuadSubmissionLocked(width, height);
    }

    static void EnableAnchoredDepth(double convergence, double stereo_boost) {
        auto& depth = Layer().resolved_settings_.depthxr;
        depth.enabled = true;
        depth.convergence = convergence;
        depth.stereo_boost = stereo_boost;
        depth.depth_anchor = true;
        Layer().ResetDepthAnchorToggleState();
    }

    // The app submits the views as located; Depth Anchor restores them.
    static std::vector<XrCompositionLayerProjectionView> Submit(XrTime time, const std::vector<XrView>& located) {
        std::vector<XrCompositionLayerProjectionView> submitted(2, {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW});
        for (uint32_t i = 0; i < 2; ++i) {
            submitted[i].pose = located[i].pose;
            submitted[i].fov = located[i].fov;
        }
        auto& layer = Layer();
        const OpenXrLayer::DepthSubmissionGeometry* geometry = nullptr;
        XrTime matched = 0;
        Expect(layer.FindDepthSubmissionGeometry(time, kLocalSpace, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 2,
                                                 &geometry, &matched) &&
                   geometry,
               "Depth Anchor must have cached the frame's submission geometry");
        const uint32_t restored = layer.RestoreDepthSubmissionGeometry(
            std::span<XrCompositionLayerProjectionView>(submitted), 0, *geometry, XrPosef{{0, 0, 0, 1}, {0, 0, 0}},
            false);
        Expect(restored == 2, "Depth Anchor must restore both views");
        return submitted;
    }

    static XrVisibilityMaskKHR Mask(std::vector<XrVector2f>& vertices) {
        XrVisibilityMaskKHR mask{XR_TYPE_VISIBILITY_MASK_KHR};
        vertices.assign(4, {});
        mask.vertexCapacityInput = 4;
        mask.vertices = vertices.data();
        Expect(Layer().GetVisibilityMaskKHR(kSession, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 0,
                                            XR_VISIBILITY_MASK_TYPE_HIDDEN_TRIANGLE_MESH_KHR, &mask) == XR_SUCCESS,
               "xrGetVisibilityMaskKHR must succeed");
        return mask;
    }

    // The frame path: the stand-in runtime's xrEndFrame, and the fill's and
    // the OSD's renderers on stand-in upload paths (no graphics device).
    static void StartFrames(bool osd) {
        auto& layer = Layer();
        FrameRuntime::Reset();
        StandInGraphics::fill_uploads = 0;
        StandInGraphics::osd_uploads = 0;
        layer.next_end_frame_ = &FrameRuntime::EndFrame;
        OsdDispatch api{};
        api.formats = &FrameRuntime::Formats;
        api.create = &FrameRuntime::Create;
        api.images = &FrameRuntime::Images;
        api.acquire = &FrameRuntime::Acquire;
        api.wait = &FrameRuntime::Wait;
        api.release = &FrameRuntime::Release;
        api.destroy = &FrameRuntime::Destroy;
        api.create_space = &FrameRuntime::Space;
        api.destroy_space = &FrameRuntime::DestroySpace;
        layer.crop_fill_.SetEyeSize(kFillEye, kFillEye);
        layer.crop_fill_.SetRedrawInterval(std::chrono::milliseconds(0));
        layer.crop_fill_.Initialize(kSession, std::make_unique<StandInGraphics>(), "", 16, api,
                                    &FakeRuntime::LocateViews, &layer.logger_);
        layer.osd_.InitializeGraphics(kSession, std::make_unique<StandInGraphics>(), "", 16, api, &layer.logger_,
                                      "tests");
        std::scoped_lock lock(layer.mutex_);
        OsdSettings& settings = layer.resolved_settings_.core.osd;
        settings.enabled = osd;
        settings.show_performance = false; // its sampler reads the real GPU
        settings.compact_show_performance = false;
        layer.osd_monitoring_.store(osd);
        ++layer.osd_settings_revision_;
    }

    static void StopFrames() {
        Layer().osd_.Shutdown();
        Layer().crop_fill_.Shutdown();
    }

    // One frame for the runtime, as the game's xrEndFrame (which prepares the
    // OSD first) and Frame Generation's presenter thread (which does not)
    // both end them.
    static XrResult EndFrame(const XrFrameEndInfo& info, bool prepare_osd = true) {
        auto& layer = Layer();
        if (prepare_osd) {
            std::scoped_lock lock(layer.mutex_);
            layer.PrepareOsd();
        }
        return layer.SubmitRuntimeFrame(kSession, &info);
    }

    // The settings file changed while the game runs: resolved again for it.
    static void Reload(const CropSettings& defaults, bool core_enabled = true) {
        auto& layer = Layer();
        std::scoped_lock lock(layer.mutex_);
        const OsdSettings osd = layer.resolved_settings_.core.osd;
        layer.config_ = {};
        layer.config_.core.enabled = core_enabled;
        layer.config_.core.osd = osd;
        layer.config_.crop.enabled = true;
        layer.config_.crop.defaults = defaults;
        ++layer.config_generation_;
        layer.RefreshResolvedSettings();
    }

    static bool FillWanted() { return Layer().crop_fill_wanted_.load(); }
    static CropFillStatus FillStatus() { return Layer().crop_fill_.Status(); }
};

} // namespace depthxr

namespace {

using Peer = depthxr::PerformanceCropTestPeer;

void TestCropScalesRecommendationAndLocatedFov() {
    const depthxr::CropSettings crop = Edges(10.0, 20.0, 15.0, 5.0);
    Peer::Start(crop);
    Expect(Peer::State() == "no-query", "Before the view size query the crop reports no-query");
    const auto unlocated = Peer::Locate(1000);
    ExpectFov(unlocated[0].fov, ExpectedCrop({}, 0), "No FOV is cropped before the view size query");

    const auto views = Peer::Enumerate();
    Expect(FakeRuntime::properties_calls == 1, "The layer must ask the runtime for fovMutable when the game did not");
    for (uint32_t i = 0; i < 2; ++i) {
        Expect(views[i].recommendedImageRectWidth == 3200 && views[i].recommendedImageRectHeight == 2520,
               "The recommendation must scale by the kept tangent spans (4000x3600 -> 3200x2520), got " +
                   std::to_string(views[i].recommendedImageRectWidth) + "x" +
                   std::to_string(views[i].recommendedImageRectHeight));
        Expect(views[i].maxImageRectWidth == 8192 && views[i].maxImageRectHeight == 8192,
               "The maximum image size must stay the runtime's");
    }
    // A repeated query (games enumerate twice or more) gives the same answer.
    const auto again = Peer::Enumerate();
    Expect(again[0].recommendedImageRectWidth == 3200, "A repeated view size query must not crop twice");

    const auto located = Peer::Locate(2000);
    ExpectFov(located[0].fov, ExpectedCrop(crop, 0), "The left eye's FOV must be cropped in tangent space");
    ExpectFov(located[1].fov, ExpectedCrop(crop, 1), "The right eye's FOV must be cropped (outer is its right edge)");
    Expect(located[0].pose.position.x == kEyePosition[0].x, "The crop must not move the eye");
    Expect(Peer::State() == "pending", "Cropped without swapchains yet: pending");
    Expect(Peer::OsdModules().find("Crop") != std::string::npos, "The OSD's modules row must name the crop");

    Peer::Swapchain(1024, 512); // a HUD layer
    Expect(Peer::State() == "pending", "A HUD-sized swapchain says nothing about the eyes");
    Peer::Swapchain(3200, 2520);
    Expect(Peer::State() == "active", "A swapchain at the recommendation means the crop is honored");
    Expect(Peer::Reason().find("3200x2520 per eye") != std::string::npos, "The reason names the size: " + Peer::Reason());
    Peer::Swapchain(4000, 3600);
    Expect(Peer::State() == "full-size", "A full-size eye swapchain must be reported");
    Expect(Peer::Reason().find("4000x3600") != std::string::npos, "The reason names the kept size: " + Peer::Reason());
}

void TestCropNeedsMutableFov() {
    const depthxr::CropSettings crop = Edges(10.0, 10.0, 10.0, 0.0);
    Peer::Start(crop, true, false);
    const XrViewConfigurationProperties properties = Peer::AppProperties();
    Expect(properties.fovMutable == XR_FALSE, "fovMutable must pass through unchanged (never claimed mutable)");
    const auto views = Peer::Enumerate();
    Expect(FakeRuntime::properties_calls == 1, "The game's own fovMutable answer must be reused");
    Expect(views[0].recommendedImageRectWidth == 4000 && views[0].recommendedImageRectHeight == 3600,
           "An immutable runtime keeps the native recommendation");
    ExpectFov(Peer::Locate(1000)[0].fov, ExpectedCrop({}, 0), "An immutable runtime keeps the native FOV");
    Expect(Peer::State() == "immutable", "An immutable runtime must be reported");
    Expect(Peer::OsdModules().find("Crop") == std::string::npos, "The OSD must not claim an inactive crop");

    Peer::Start(crop, true, std::nullopt);
    Peer::Enumerate();
    Expect(Peer::State() == "immutable", "A failed fovMutable query must keep the crop off");

    Peer::Start(crop, true, true);
    Expect(Peer::AppProperties().fovMutable == XR_TRUE, "A mutable answer passes through unchanged");
    Peer::Enumerate();
    Expect(FakeRuntime::properties_calls == 1 && Peer::State() == "pending",
           "The game's own mutable answer is used without a second query");
}

void TestCropOffWithQuadviewsAndConflictingLayers() {
    const depthxr::CropSettings crop = Edges(10.0, 10.0, 10.0, 0.0);
    Peer::Start(crop);
    Peer::Settings().quadviews.enabled = true;
    const auto views = Peer::Enumerate();
    // Quadviews on for a game that is neither Direct3D 11 nor 12: the layer
    // composes no quad views for it, and the crop stays off as before.
    Expect(views[0].recommendedImageRectWidth == 4000, "Quadviews keeps the native recommendation");
    ExpectFov(Peer::Locate(1000)[0].fov, ExpectedCrop({}, 0), "Quadviews keeps the native FOV");
    Expect(Peer::State() == "quadviews" && Peer::Reason().find("Quadviews") != std::string::npos &&
               Peer::Reason().find("Direct3D 11 and Direct3D 12 games only") != std::string::npos,
           "Quadviews must be named as the reason, with the games the crop works in: " + Peer::Reason());

    // The runtime's own quad views (a Varjo headset): the runtime owns their
    // fields of view and sizes, and the crop leaves them alone.
    Peer::Start(crop);
    Peer::UseQuadViews({}, true);
    Expect(Peer::Enumerate()[0].recommendedImageRectWidth == 4000,
           "The runtime's own quad views keep the native recommendation");
    ExpectFov(Peer::Locate(1000)[0].fov, ExpectedCrop({}, 0), "The runtime's own quad views keep the native FOV");
    Expect(Peer::State() == "quadviews" && Peer::Reason().find("runtime's own quad views") != std::string::npos,
           "The runtime's own quad views must be named as the reason: " + Peer::Reason());

    Peer::Start(crop, true, true, "below");
    Expect(Peer::Enumerate()[0].recommendedImageRectWidth == 4000, "The fov_crop layer keeps the crop off");
    Expect(Peer::State() == "layer-conflict" && Peer::Reason().find("OpenXR-Layer-crop-fov") != std::string::npos,
           "The conflicting layer must be named");

    // Quad-Views-Foveated keeps the crop off only where it changes this
    // game's views: in the games it works on, which its version and the
    // game's graphics API decide (config_tests). Above VectorXR it may turn
    // the game's quad views into the stereo views VectorXR sees;
    // below, a stereo game's views are changed only by the field-of-view
    // override of its settings: either way two layers changing the FOV.
    struct QuadViewsFoveatedCase {
        const char* position;
        bool works;
        bool fov_override;
        bool conflict;
        const char* reason; // what the status must say of a conflict
    };
    const QuadViewsFoveatedCase cases[] = {
        {"above", true, true, true, "works on this game"},
        {"above", true, false, true, "works on this game"},
        {"below", true, true, true, "its settings change the field of view"},
        // Below with no override: the quad views it may give the game are a
        // view configuration the crop leaves alone.
        {"below", true, false, false, ""},
        // Not a game it works on: it bypasses itself, wherever it is.
        {"above", false, true, false, ""},
        {"above", false, false, false, ""},
        {"below", false, true, false, ""},
        {"below", false, false, false, ""},
    };
    for (const QuadViewsFoveatedCase& test : cases) {
        const std::string what = std::string("Quad-Views-Foveated ") + test.position +
                                 (test.works ? ", a game it works on" : ", a game it does not work on") +
                                 (test.fov_override ? ", FOV override possible" : ", no FOV override");
        Peer::Start(crop, true, true, "absent", "absent", test.position, test.works, test.fov_override);
        const std::uint32_t width = Peer::Enumerate()[0].recommendedImageRectWidth;
        if (test.conflict) {
            Expect(width == 4000, what + ": the crop must stay off");
            ExpectFov(Peer::Locate(1000)[0].fov, ExpectedCrop({}, 0), what + ": the native FOV is kept");
            Expect(Peer::State() == "layer-conflict" &&
                       Peer::Reason().find(std::string("Quad-Views-Foveated is loaded ") + test.position) !=
                           std::string::npos &&
                       Peer::Reason().find(test.reason) != std::string::npos,
                   what + ": it must be named as the conflicting layer, with why: " + Peer::Reason());
            Expect(FakeRuntime::properties_calls == 0, "A conflicting layer needs no fovMutable query");
        } else {
            Expect(width == 3600, what + ": the crop must apply, got a width of " + std::to_string(width));
            ExpectFov(Peer::Locate(1000)[0].fov, ExpectedCrop(crop, 0), what + ": the FOV must be cropped");
            Expect(Peer::State() == "pending" && Peer::Reason().find("Quad-Views-Foveated") == std::string::npos,
                   what + ": the status must not name it: " + Peer::State() + " " + Peer::Reason());
        }
    }
    // The defaults (nothing known of the game or of its settings) keep the
    // crop off beside it, as before.
    for (const char* position : {"above", "below"}) {
        Peer::Start(crop, true, true, "absent", "absent", position);
        Expect(Peer::Enumerate()[0].recommendedImageRectWidth == 4000 && Peer::State() == "layer-conflict",
               "With nothing known, Quad-Views-Foveated keeps the crop off");
    }
    // Below VectorXR and giving the game quad views: the session's view
    // configuration is not stereo, and nothing of it is cropped.
    Peer::Start(crop, true, true, "absent", "absent", "below", true, false);
    Peer::Enumerate();
    Peer::BeginWith(XR_VIEW_CONFIGURATION_TYPE_PRIMARY_QUAD_VARJO);
    Expect(Peer::State() == "not-stereo" && Peer::OsdModules().find("Crop") == std::string::npos,
           "A quad-view session through Quad-Views-Foveated below is left alone: " + Peer::State() + " " +
               Peer::Reason());
    // OpenXR-Layer-crop-fov keeps it off whatever Quad-Views-Foveated does.
    Peer::Start(crop, true, true, "above", "absent", "below", false, false);
    Expect(Peer::Enumerate()[0].recommendedImageRectWidth == 4000 && Peer::State() == "layer-conflict" &&
               Peer::Reason().find("OpenXR-Layer-crop-fov") != std::string::npos,
           "The fov_crop layer still keeps the crop off beside a Quad-Views-Foveated that does not");

    Peer::Start(crop, true, true, "absent", "above");
    const auto toolkit_views = Peer::Enumerate();
    Expect(toolkit_views[0].recommendedImageRectWidth == 3600,
           "OpenXR Toolkit alone does not stop the crop: " + Peer::State() + " / " + Peer::Reason());
    Expect(Peer::Reason().find("OpenXR Toolkit") != std::string::npos, "OpenXR Toolkit's FOV override is warned about");

    // Below VectorXR the Toolkit works from the uncropped views: the log
    // says what that does to its foveation and its sizes.
    const auto logs = std::filesystem::temp_directory_path() / "vectorxr-test-performance-crop";
    std::filesystem::create_directories(logs);
    Peer::LogTo(logs / "toolkit.log");
    Peer::Start(crop, true, true, "absent", "below");
    Expect(Peer::Enumerate()[0].recommendedImageRectWidth == 3600, "OpenXR Toolkit below does not stop the crop either");
    const std::string log = Peer::Log();
    Expect(log.find("Performance Crop: OpenXR Toolkit is loaded below VectorXR") != std::string::npos &&
               log.find("foveated rendering") != std::string::npos && log.find("compound") != std::string::npos,
           "With OpenXR Toolkit below, the log warns of its foveation and of the sizes compounding");
}

// The tangent-space window a focus view covers, as the layer makes it
// without a crop: `percent` of the eye's span about `center`, moved to stay
// inside [low, high].
std::pair<double, double> FocusWindow(double low, double high, double center, double percent, double clamp_low,
                                      double clamp_high) {
    const double size = (high - low) * percent / 100.0;
    if (size >= clamp_high - clamp_low) {
        return {clamp_low, clamp_high};
    }
    double from = center - 0.5 * size, to = center + 0.5 * size;
    if (from < clamp_low) {
        to += clamp_low - from;
        from = clamp_low;
    }
    if (to > clamp_high) {
        from -= to - clamp_high;
        to = clamp_high;
    }
    return {from, to};
}

depthxr::QuadViewsSettings QuadSettings(double horizontal_percent = 40.0, double vertical_percent = 40.0) {
    depthxr::QuadViewsSettings settings;
    settings.tracking_mode = depthxr::QuadViewsTrackingMode::Head;
    settings.focus_horizontal_size_percent = horizontal_percent;
    settings.focus_vertical_size_percent = vertical_percent;
    settings.focus_scale = 1.0;
    settings.peripheral_scale = 0.5;
    return settings;
}

// Performance Crop with VectorXR Quadviews, in a Direct3D 11 or 12 game on a
// stereo runtime: the layer invents the four views from the runtime's two,
// cropped first. The peripheral views are the cropped eyes at their smaller
// size, the focus views keep their size and lie inside them (pushed to an
// edge by the configured offset here, as a gaze does), and each eye's canvas
// is the cropped eye's.
void TestCropWithQuadviews() {
    constexpr double kTolerance = 2e-6;
    const depthxr::CropSettings crop = Edges(10.0, 20.0, 15.0, 5.0);

    // Without the crop: the views as they are today.
    Peer::Start(crop, false);
    Peer::UseQuadViews(QuadSettings());
    const auto plain_sizes = Peer::EnumerateQuad();
    Expect(plain_sizes[0].recommendedImageRectWidth == 2000 && plain_sizes[0].recommendedImageRectHeight == 1800 &&
               plain_sizes[2].recommendedImageRectWidth == 1600 && plain_sizes[2].recommendedImageRectHeight == 1440 &&
               Peer::QuadCanvasBase() == std::pair<uint32_t, uint32_t>(4000, 3600),
           "Without the crop the quad views have the sizes Quadviews gives them");
    const auto plain = Peer::LocateQuad(1000);
    for (uint32_t eye = 0; eye < 2; ++eye) {
        Expect(std::memcmp(&plain[eye].fov, &kRuntimeFov[eye], sizeof(XrFovf)) == 0,
               "Without the crop a peripheral view is the runtime's eye, bit for bit");
        const auto across = FocusWindow(Tan(kRuntimeFov[eye].angleLeft), Tan(kRuntimeFov[eye].angleRight), 0.0, 40.0,
                                        Tan(kRuntimeFov[eye].angleLeft), Tan(kRuntimeFov[eye].angleRight));
        Expect(std::abs(Tan(plain[2 + eye].fov.angleLeft) - across.first) < kTolerance &&
                   std::abs(Tan(plain[2 + eye].fov.angleRight) - across.second) < kTolerance,
               "Without the crop a focus view is 40% of its eye about the middle");
    }
    Expect(Peer::State() == "off" && Peer::OsdModules().find("Crop") == std::string::npos,
           "Without the crop nothing is reported");

    // With it.
    Peer::Start(crop);
    Peer::UseQuadViews(QuadSettings());
    Expect(Peer::State() == "no-query", "Before the view size query the crop reports no-query");
    const auto sizes = Peer::EnumerateQuad();
    Expect(FakeRuntime::properties_calls == 1, "The layer asks the runtime for fovMutable at the quad view size query");
    for (uint32_t eye = 0; eye < 2; ++eye) {
        // 4000x3600 cropped to 3200x2520, at the peripheral scale of 0.5.
        Expect(sizes[eye].recommendedImageRectWidth == 1600 && sizes[eye].recommendedImageRectHeight == 1260,
               "A peripheral view's recommendation is the cropped eye's, scaled: " +
                   std::to_string(sizes[eye].recommendedImageRectWidth) + "x" +
                   std::to_string(sizes[eye].recommendedImageRectHeight));
        Expect(sizes[2 + eye].recommendedImageRectWidth == plain_sizes[2 + eye].recommendedImageRectWidth &&
                   sizes[2 + eye].recommendedImageRectHeight == plain_sizes[2 + eye].recommendedImageRectHeight,
               "A focus view the crop does not reach keeps its size");
        Expect(sizes[eye].maxImageRectWidth == 8192 && sizes[2 + eye].maxImageRectHeight == 8192,
               "The maximum image sizes stay the runtime's");
    }
    Expect(Peer::QuadCanvasBase() == std::pair<uint32_t, uint32_t>(3200, 2520),
           "Each eye's canvas is made from the cropped eye's size");
    Expect(Peer::EnumerateQuad()[0].recommendedImageRectWidth == 1600, "A repeated query does not crop twice");
    // A stereo query in the same game gets the cropped stereo sizes.
    Expect(Peer::Enumerate()[0].recommendedImageRectWidth == 3200, "The stereo sizes are cropped too");

    const auto located = Peer::LocateQuad(2000);
    for (uint32_t eye = 0; eye < 2; ++eye) {
        const depthxr::ViewFov cropped = ExpectedCrop(crop, eye);
        ExpectFov(located[eye].fov, cropped, "A peripheral view is the cropped eye");
        const XrFovf& focus = located[2 + eye].fov;
        const auto across = FocusWindow(Tan(kRuntimeFov[eye].angleLeft), Tan(kRuntimeFov[eye].angleRight), 0.0, 40.0,
                                        std::tan(cropped.angle_left), std::tan(cropped.angle_right));
        const auto upward = FocusWindow(Tan(kRuntimeFov[eye].angleDown), Tan(kRuntimeFov[eye].angleUp), 0.0, 40.0,
                                        std::tan(cropped.angle_down), std::tan(cropped.angle_up));
        Expect(std::abs(Tan(focus.angleLeft) - across.first) < kTolerance &&
                   std::abs(Tan(focus.angleRight) - across.second) < kTolerance &&
                   std::abs(Tan(focus.angleDown) - upward.first) < kTolerance &&
                   std::abs(Tan(focus.angleUp) - upward.second) < kTolerance,
               "A focus view keeps 40% of the uncropped eye, where it was");
        Expect(std::memcmp(&located[2 + eye].pose, &located[eye].pose, sizeof(XrPosef)) == 0 &&
                   located[eye].pose.position.x == kEyePosition[eye].x,
               "The crop moves no eye");
        // As large as without the crop, where the crop does not reach it.
        Expect(std::abs((Tan(focus.angleRight) - Tan(focus.angleLeft)) -
                        (Tan(plain[2 + eye].fov.angleRight) - Tan(plain[2 + eye].fov.angleLeft))) < kTolerance,
               "The crop does not shrink a focus view");
        // On the canvas the focus view covers as many pixels as it renders
        // (one to one at the focus density, as without the crop).
        const depthxr::FrameGenComposeEye composed = depthxr::BuildFrameGenComposeEye(
            {located[eye].fov.angleLeft, located[eye].fov.angleRight, located[eye].fov.angleUp,
             located[eye].fov.angleDown},
            {focus.angleLeft, focus.angleRight, focus.angleUp, focus.angleDown}, {3200, 2520},
            {sizes[2 + eye].recommendedImageRectWidth, sizes[2 + eye].recommendedImageRectHeight}, 25.0, 0.0);
        Expect(composed.focus_rect[0] >= 0.0f && composed.focus_rect[1] >= 0.0f && composed.focus_rect[2] <= 1.0f &&
                   composed.focus_rect[3] <= 1.0f &&
                   std::abs((composed.focus_rect[2] - composed.focus_rect[0]) * 3200.0 - 1600.0) < 2.0 &&
                   std::abs((composed.focus_rect[3] - composed.focus_rect[1]) * 2520.0 - 1440.0) < 2.0,
               "The focus view lies inside the cropped canvas at its own size in pixels");
    }
    Expect(Peer::State() == "pending" && Peer::OsdModules().find("Crop") != std::string::npos,
           "The crop is applied to the quad views");

    // The session begins with the quad views: not "not-stereo", and judged
    // by the peripheral views the game submits, not by swapchain sizes (a
    // focus view's swapchain is larger than a cropped peripheral view's).
    Peer::Swapchain(1600, 1440);
    Peer::Swapchain(1600, 1260);
    Peer::BeginWith(XR_VIEW_CONFIGURATION_TYPE_PRIMARY_QUAD_VARJO);
    Peer::Swapchain(1600, 1440);
    Expect(Peer::State() == "pending" && Peer::Reason().find("1600x1260 per peripheral view") != std::string::npos,
           "A quad-view session's swapchains say nothing by their size: " + Peer::State() + " " + Peer::Reason());
    Expect(Peer::OsdModules().find("Crop") != std::string::npos, "The OSD names the crop in a quad-view session");
    Peer::SubmitQuadPeripheral(1600, 1260);
    Expect(Peer::State() == "active" && Peer::Reason().find("1600x1260 per peripheral view") != std::string::npos &&
               Peer::Reason().find("focus views keep their size") != std::string::npos,
           "Peripheral views at the recommendation mean the crop is honored: " + Peer::Reason());
    Peer::SubmitQuadPeripheral(2000, 1800);
    Expect(Peer::State() == "active", "The submission is judged once");

    // A game that keeps full-size peripheral views.
    Peer::Start(crop);
    Peer::UseQuadViews(QuadSettings());
    Peer::EnumerateQuad();
    Peer::BeginWith(XR_VIEW_CONFIGURATION_TYPE_PRIMARY_QUAD_VARJO);
    Peer::SubmitQuadPeripheral(2000, 1800);
    Expect(Peer::State() == "full-size" && Peer::Reason().find("2000x1800") != std::string::npos,
           "Full-size peripheral views are reported: " + Peer::Reason());

    // Quadviews on, but the game begins a stereo session: the stereo crop,
    // and the swapchains made before the session began are judged then.
    Peer::Start(crop);
    Peer::UseQuadViews(QuadSettings());
    Peer::Enumerate();
    Peer::Swapchain(3200, 2520);
    Expect(Peer::State() == "pending", "Before the session says which views it uses a swapchain waits");
    Peer::BeginWith(XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO);
    Expect(Peer::State() == "active", "A stereo session's swapchains are judged when it begins");
    ExpectFov(Peer::Locate(1000)[0].fov, ExpectedCrop(crop, 0), "A stereo session's views are cropped");

    // The focus view pushed toward the cropped edges (the offset stands in
    // for a gaze): whole, its size kept, and inside the cropped eye, its
    // edge on the cropped eye's exactly.
    depthxr::QuadViewsSettings pushed = QuadSettings();
    pushed.horizontal_offset_degrees = -40.0;
    pushed.vertical_offset_degrees = 35.0;
    Peer::Start(crop);
    Peer::UseQuadViews(pushed);
    Peer::EnumerateQuad();
    const auto edge = Peer::LocateQuad(3000);
    for (uint32_t eye = 0; eye < 2; ++eye) {
        const XrFovf& outer = edge[eye].fov;
        const XrFovf& focus = edge[2 + eye].fov;
        Expect(focus.angleLeft == outer.angleLeft && focus.angleUp == outer.angleUp,
               "A focus view pushed past the cropped edge stops on it exactly");
        Expect(focus.angleRight < outer.angleRight && focus.angleDown > outer.angleDown &&
                   focus.angleRight > focus.angleLeft && focus.angleUp > focus.angleDown,
               "It stays inside the cropped eye");
        Expect(std::abs((Tan(focus.angleRight) - Tan(focus.angleLeft)) -
                        0.4 * (Tan(kRuntimeFov[eye].angleRight) - Tan(kRuntimeFov[eye].angleLeft))) < kTolerance &&
                   std::abs((Tan(focus.angleUp) - Tan(focus.angleDown)) -
                            0.4 * (Tan(kRuntimeFov[eye].angleUp) - Tan(kRuntimeFov[eye].angleDown))) < kTolerance,
               "Held at the edge it keeps its size");
        // Without the crop the same offset would put it past the cropped edge.
        Expect(std::tan(pushed.horizontal_offset_degrees * 3.14159265358979323846 / 180.0) -
                       0.2 * (Tan(kRuntimeFov[eye].angleRight) - Tan(kRuntimeFov[eye].angleLeft)) <
                   Tan(outer.angleLeft),
               "The offset reaches past the cropped edge");
    }

    // A focus view wider than what the crop kept (90% against 80%) is the
    // cropped eye across, and its recommended width follows.
    Peer::Start(crop);
    Peer::UseQuadViews(QuadSettings(90.0, 40.0));
    const auto wide_sizes = Peer::EnumerateQuad();
    Expect(wide_sizes[2].recommendedImageRectWidth == 3200 && wide_sizes[2].recommendedImageRectHeight == 1440,
           "A focus view wider than the cropped eye is sized for the cropped eye's width: " +
               std::to_string(wide_sizes[2].recommendedImageRectWidth));
    const auto wide = Peer::LocateQuad(4000);
    Expect(wide[2].fov.angleLeft == wide[0].fov.angleLeft && wide[2].fov.angleRight == wide[0].fov.angleRight &&
               wide[3].fov.angleLeft == wide[1].fov.angleLeft && wide[3].fov.angleRight == wide[1].fov.angleRight,
           "A focus view wider than the cropped eye is the cropped eye across");

    // Before the game asks for its view sizes nothing is cropped.
    Peer::Start(crop);
    Peer::UseQuadViews(QuadSettings());
    Expect(std::memcmp(&Peer::LocateQuad(5000)[0].fov, &kRuntimeFov[0], sizeof(XrFovf)) == 0,
           "No quad view is cropped before the view size query");

    // A runtime with an immutable field of view keeps it off.
    Peer::Start(crop, true, false);
    Peer::UseQuadViews(QuadSettings());
    Expect(Peer::EnumerateQuad()[0].recommendedImageRectWidth == 2000 && Peer::State() == "immutable" &&
               std::memcmp(&Peer::LocateQuad(6000)[0].fov, &kRuntimeFov[0], sizeof(XrFovf)) == 0,
           "An immutable runtime keeps the quad views as they are");
}

void TestCropIsRestartRequired() {
    const depthxr::CropSettings crop = Edges(10.0, 10.0, 10.0, 0.0);
    Peer::Start(crop, false);
    Peer::Enumerate();
    Expect(Peer::State() == "off", "Unconfigured crop is off");
    static_cast<depthxr::CropSettings&>(Peer::Settings().crop) = crop;
    Peer::Settings().crop.enabled = true;
    Expect(Peer::State() == "restart", "Turned on after the view size query: restart");
    Expect(Peer::Enumerate()[0].recommendedImageRectWidth == 4000, "Turned on late, the recommendation stays native");
    ExpectFov(Peer::Locate(1000)[0].fov, ExpectedCrop({}, 0), "Turned on late, the FOV stays native");

    Peer::Start(crop);
    Peer::Enumerate();
    Peer::Settings().crop.top = 30.0;
    Expect(Peer::State() == "restart", "Changed after the view size query: restart");
    ExpectFov(Peer::Locate(1000)[0].fov, ExpectedCrop(crop, 0),
              "Changed settings must not reach the FOV before a restart (the images were sized for the latched crop)");
}

void TestCropNeedsNoTracking() {
    const depthxr::CropSettings crop = Edges(10.0, 20.0, 15.0, 5.0);
    // Before the first head pose a runtime gives the FOVs without a valid
    // pose: a game that takes its projection from that locate must get the
    // cropped one its images were sized for.
    Peer::Start(crop);
    Peer::Enumerate();
    FakeRuntime::pose_valid = false;
    std::vector<XrView> views(2, {XR_TYPE_VIEW});
    for (int call = 0; call < 3; ++call) {
        Peer::LocateInto(1000 + call, views);
        ExpectFov(views[0].fov, ExpectedCrop(crop, 0),
                  "The left eye's FOV must be cropped without a valid pose (call " + std::to_string(call) + ")");
        ExpectFov(views[1].fov, ExpectedCrop(crop, 1), "The right eye's FOV must be cropped without a valid pose");
    }
    FakeRuntime::pose_valid = true;
    Peer::LocateInto(2000, views);
    ExpectFov(views[0].fov, ExpectedCrop(crop, 0), "The FOV must stay the cropped one once the pose is valid");

    // A runtime that leaves the views untouched without a pose (PimaxXR):
    // what the game's array holds is never cropped a second time.
    FakeRuntime::pose_valid = false;
    FakeRuntime::writes_views_without_pose = false;
    for (int call = 0; call < 3; ++call) {
        Peer::LocateInto(3000 + call, views);
        ExpectFov(views[0].fov, ExpectedCrop(crop, 0), "Views the runtime did not write must not be cropped again");
    }
    std::vector<XrView> untouched(2, {XR_TYPE_VIEW});
    Peer::LocateInto(4000, untouched);
    Expect(untouched[0].fov.angleLeft == 0.0f && untouched[0].fov.angleRight == 0.0f &&
               untouched[1].fov.angleUp == 0.0f,
           "Views the runtime never wrote must come back as they were");

    // Without the crop nothing is touched without a pose.
    Peer::Start(crop, false);
    Peer::Enumerate();
    FakeRuntime::pose_valid = false;
    ExpectFov(Peer::Locate(1000)[0].fov, ExpectedCrop({}, 0), "No crop, no change without a valid pose");
}

void TestCropOutlastsTheSuiteSwitch() {
    const depthxr::CropSettings crop = Edges(10.0, 20.0, 15.0, 5.0);
    Peer::Start(crop);
    Peer::Enumerate();
    ExpectFov(Peer::Locate(1000)[1].fov, ExpectedCrop(crop, 1), "Cropped with the suite on");
    // Switched off while the game runs: its images keep the size they were
    // recommended, so the FOV rendered into them stays the cropped one.
    Peer::Settings().core.enabled = false;
    const auto off = Peer::Locate(2000);
    ExpectFov(off[0].fov, ExpectedCrop(crop, 0), "The latched crop must hold with the suite switched off (left)");
    ExpectFov(off[1].fov, ExpectedCrop(crop, 1), "The latched crop must hold with the suite switched off (right)");
    Expect(Peer::Enumerate()[0].recommendedImageRectWidth == 3200,
           "The recommendation must stay the cropped one with the suite switched off");
    Expect(Peer::State() == "restart", "Still applied but no longer wanted: restart, got " + Peer::State());
    FakeRuntime::pose_valid = false;
    ExpectFov(Peer::Locate(3000)[0].fov, ExpectedCrop(crop, 0),
              "The latched crop must hold with the suite off and no valid pose");
    FakeRuntime::pose_valid = true;
    Peer::Settings().core.enabled = true;
    ExpectFov(Peer::Locate(4000)[0].fov, ExpectedCrop(crop, 0), "Cropped once with the suite on again");
    Expect(Peer::State() == "pending", "Wanted again with the same edges: applied");

    // A suite that was off when the game asked for its sizes stays uncropped.
    Peer::Start(crop);
    Peer::Settings().core.enabled = false;
    Expect(Peer::Enumerate()[0].recommendedImageRectWidth == 4000, "Suite off at the query: native sizes");
    Peer::Settings().core.enabled = true;
    ExpectFov(Peer::Locate(1000)[0].fov, ExpectedCrop({}, 0), "Suite off at the query: the FOV stays native");
}

void TestCropSizesAreRoundedAndLoggedOnce() {
    const auto count = [](const std::string& text, const std::string& what) {
        std::size_t found = 0;
        for (std::size_t at = text.find(what); at != std::string::npos; at = text.find(what, at + 1)) ++found;
        return found;
    };
    const auto logs = std::filesystem::temp_directory_path() / "vectorxr-test-performance-crop";
    std::filesystem::create_directories(logs);
    Peer::LogTo(logs / "crop.log");
    // 7% + 6% off 2468 leaves 2147.16: down to 2144. 9% off 3600 leaves
    // 3276, a multiple of four already.
    Peer::Start(Edges(9.0, 0.0, 7.0, 6.0));
    FakeRuntime::recommended_width = 2468;
    for (int query = 0; query < 5; ++query) {
        const auto views = Peer::Enumerate();
        Expect(views[0].recommendedImageRectWidth == 2144 && views[0].recommendedImageRectHeight == 3276,
               "A cut size must be rounded down to a multiple of 4, got " +
                   std::to_string(views[0].recommendedImageRectWidth) + "x" +
                   std::to_string(views[0].recommendedImageRectHeight));
    }
    const std::string line = "Performance Crop: recommended view sizes";
    Expect(count(Peer::Log(), line) == 1, "The recommended sizes must be logged once, not at every query: " +
                                              std::to_string(count(Peer::Log(), line)));
    // The runtime's sizes changed (a render-scale setting in its own tool).
    FakeRuntime::recommended_width = 3000;
    Expect(Peer::Enumerate()[0].recommendedImageRectWidth == 2608, "3000 x 0.87 = 2610 must recommend 2608");
    Peer::Enumerate();
    const std::string log = Peer::Log();
    Expect(count(log, line) == 2 && log.find("3000x3600 -> 2608x3276") != std::string::npos,
           "Changed sizes must be logged once more");
    // An axis that is not cut keeps the runtime's size, whatever it is.
    Peer::Start(Edges(10.0, 10.0, 0.0, 0.0));
    FakeRuntime::recommended_width = 2467;
    const auto uncut = Peer::Enumerate();
    Expect(uncut[0].recommendedImageRectWidth == 2467 && uncut[0].recommendedImageRectHeight == 2880,
           "Only the cut axis is resized");
}

void TestCropComposesWithDepthAnchor() {
    const depthxr::CropSettings crop = Edges(10.0, 20.0, 15.0, 5.0);
    for (const double convergence : {0.05, -0.04}) {
        Peer::Start(crop);
        Peer::Enumerate();
        Peer::EnableAnchoredDepth(convergence, 1.25);
        constexpr XrTime kTime = 5'000'000'000;
        const auto rendered = Peer::Locate(kTime);
        // Rendered: the runtime's FOV shifted by convergence (tangent), then cropped.
        for (uint32_t eye = 0; eye < 2; ++eye) {
            const double shift = eye == 0 ? convergence : -convergence;
            const XrFovf& native = kRuntimeFov[eye];
            const depthxr::ViewFov shifted{std::atan(Tan(native.angleLeft) + shift),
                                           std::atan(Tan(native.angleRight) + shift), native.angleUp, native.angleDown};
            ExpectFov(rendered[eye].fov, depthxr::CropViewFov(shifted, depthxr::CropFractionsForEye(crop, eye)),
                      "The rendered FOV must be Depth's, then cropped");
        }
        const auto submitted = Peer::Submit(kTime, rendered);
        for (uint32_t eye = 0; eye < 2; ++eye) {
            // Only Depth's delta is removed: the crop of the runtime's own
            // FOV remains, neither restored to the full FOV nor cropped twice.
            ExpectFov(submitted[eye].fov, ExpectedCrop(crop, eye),
                      "Depth Anchor must submit the cropped native FOV (eye " + std::to_string(eye) + ", convergence " +
                          std::to_string(convergence) + ")");
            const double native_span = Tan(kRuntimeFov[eye].angleRight) - Tan(kRuntimeFov[eye].angleLeft);
            const double submitted_span = Tan(submitted[eye].fov.angleRight) - Tan(submitted[eye].fov.angleLeft);
            Expect(std::abs(submitted_span / native_span - depthxr::CropRetainedWidth(crop)) < 1e-5,
                   "The submitted span must be the crop's, once");
            Expect(std::abs(submitted[eye].pose.position.x - kEyePosition[eye].x) < 1e-6,
                   "Depth Anchor must restore the native eye position");
        }
    }
}

void TestCropLeavesVisibilityMaskUnchanged() {
    Peer::Start(Edges(10.0, 10.0, 10.0, 10.0));
    Peer::Enumerate();
    std::vector<XrVector2f> vertices;
    const XrVisibilityMaskKHR mask = Peer::Mask(vertices);
    Expect(mask.vertexCountOutput == 4, "The mask's vertex count must be the runtime's");
    for (uint32_t i = 0; i < 4; ++i) {
        Expect(vertices[i].x == FakeRuntime::mask_vertices[i].x && vertices[i].y == FakeRuntime::mask_vertices[i].y,
               "The mask's view-space vertices must pass through unchanged");
    }
}

depthxr::CropSettings WithFill(depthxr::CropSettings crop,
                               depthxr::CropFillStyle style = depthxr::CropFillStyle::kHelmet) {
    crop.fill.enabled = true;
    crop.fill.style = style;
    crop.fill.softness = 10.0;
    return crop;
}

// What one runtime frame held, against the game's frame it came from.
struct FrameCheck {
    EndedFrame ended;
    bool fill{false};          // VectorXR's projection, right after the game's
    bool osd{false};           // VectorXR's quad, last
    bool game_in_order{false}; // the game's layers, the same objects, in their order, between them
    bool game_untouched{false};
    XrResult result{XR_SUCCESS};
};

// Ends `game` as one runtime frame and says what the runtime got.
FrameCheck End(const GameFrame& game, bool prepare_osd = true) {
    const std::vector<unsigned char> before = game.Bytes();
    FrameCheck check;
    check.result = Peer::EndFrame(game.info, prepare_osd);
    check.game_untouched = game.Bytes() == before;
    const std::vector<EndedFrame> ended = FrameRuntime::Ended();
    Expect(!ended.empty(), "The runtime must get every frame");
    check.ended = ended.back();
    const EndedFrame& frame = check.ended;
    check.fill = frame.fill_index >= 0;
    check.osd = frame.layers.size() >= 2 && frame.last_type == XR_TYPE_COMPOSITION_LAYER_QUAD &&
                frame.layers.back() != game.layers[1];
    // The game's projection stays the frame's first layer; the fill, when it
    // is there, is the layer right after it, before the game's quad.
    const std::size_t fill = check.fill ? 1 : 0;
    check.game_in_order = frame.layers.size() == 2 + fill + (check.osd ? 1 : 0) &&
                          frame.layers[0] == game.layers[0] && frame.layers[1 + fill] == game.layers[1] &&
                          (!check.fill || frame.fill_index == 1);
    if (check.fill) {
        // In the game's projection's own space, at its views' poses.
        Expect(frame.fill.space == game.projection.space &&
                   std::memcmp(&frame.fill_views[0].pose, &game.views[0].pose, sizeof(XrPosef)) == 0 &&
                   std::memcmp(&frame.fill_views[1].pose, &game.views[1].pose, sizeof(XrPosef)) == 0,
               "The fill must name the space and the eye poses of the projection it lies around");
    }
    Expect(frame.time == game.info.displayTime && frame.blend == game.info.environmentBlendMode,
           "The frame's time and blend mode must reach the runtime as the game gave them");
    return check;
}

// The game's cropped views for a frame.
struct Fovs {
    XrFovf fov[2];
    explicit Fovs(XrTime time) {
        const auto located = Peer::Locate(time);
        fov[0] = located[0].fov;
        fov[1] = located[1].fov;
    }
};

// Ends frames until `done` says so of one, at most five seconds.
FrameCheck EndUntil(XrTime& time, const std::function<bool(const FrameCheck&)>& done, const std::string& what) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    for (;;) {
        const Fovs fovs(time += 11);
        const GameFrame game(time, fovs.fov);
        const FrameCheck check = End(game);
        Expect(check.game_in_order && check.game_untouched, what + ": the game's layers must go on as they are");
        if (done(check)) {
            return check;
        }
        Expect(std::chrono::steady_clock::now() < deadline, what + " never happened");
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

void TestFillGoesAroundTheGamesImageAndTheOsdOver() {
    const depthxr::CropSettings crop = WithFill(Edges(10.0, 20.0, 15.0, 0.0));
    Peer::Start(crop);
    Peer::StartFrames(true);
    XrTime time = 1000;

    // Before the game asks for its view sizes nothing is cropped: there is
    // no cut area to fill.
    for (int i = 0; i < 30; ++i) {
        const Fovs fovs(time += 11);
        const GameFrame game(time, fovs.fov);
        const FrameCheck check = End(game);
        Expect(!check.fill && check.game_in_order && check.game_untouched,
               "Without a crop in effect the frame goes on without a fill");
    }
    Expect(!Peer::FillWanted() && FrameRuntime::FillSwapchain() == XR_NULL_HANDLE,
           "A fill that is not shown creates no swapchain");

    Peer::Enumerate();
    Expect(Peer::FillWanted(), "With the crop narrowing the views, the fill is wanted");
    const FrameCheck shown =
        EndUntil(time, [](const FrameCheck& check) { return check.fill && check.osd; }, "The fill and the OSD");

    // The game's projection stays layer 0; VectorXR's layer is right after
    // it, under the game's quad.
    const EndedFrame& frame = shown.ended;
    Expect(frame.layers.size() == 4 && frame.fill_index == 1 && frame.first_is_projection &&
               frame.first_views[0].subImage.swapchain == kGameEyes,
           "The runtime gets the game's projection first, then the fill, the game's quad and the OSD");
    Expect(frame.fill.layerFlags == XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT && frame.fill.next == nullptr &&
               frame.fill.viewCount == 2,
           "The fill is a stereo projection blended by its alpha (premultiplied), with nothing chained");
    Expect(frame.fill.space == kLocalSpace && frame.fill.space != kFillSpace,
           "The fill is in the game's projection's space, not head-locked");
    for (uint32_t eye = 0; eye < 2; ++eye) {
        const XrCompositionLayerProjectionView& view = frame.fill_views[eye];
        Expect(std::memcmp(&view.fov, &kRuntimeFov[eye], sizeof(XrFovf)) == 0,
               "The fill covers the runtime's own field of view, not the cropped one");
        Expect(view.next == nullptr, "The fill's views carry no depth for a runtime to reproject with");
        Expect(view.subImage.swapchain == FrameRuntime::FillSwapchain() &&
                   view.subImage.swapchain != kGameEyes && view.subImage.imageRect.offset.x == static_cast<int>(eye) * kFillEye &&
                   view.subImage.imageRect.extent.width == kFillEye && view.subImage.imageRect.extent.height == kFillEye,
               "The fill's picture is in a swapchain VectorXR created through the runtime");
    }
    // The game's projection is narrower than the fill over it: the picture
    // shows around it, through its opening the game's image.
    const Fovs fovs(time);
    Expect(Tan(fovs.fov[0].angleLeft) > Tan(kRuntimeFov[0].angleLeft) + 0.1 &&
               Tan(fovs.fov[0].angleDown) > Tan(kRuntimeFov[0].angleDown) + 0.1,
           "The game's own projection is the cropped one");
    Expect(frame.last_type == XR_TYPE_COMPOSITION_LAYER_QUAD &&
               (frame.last_flags & XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT) != 0,
           "The OSD stays the last layer, over everything");
    Expect(shown.game_untouched && shown.game_in_order,
           "The game's projection (its flags, views and depth) and its quad reach the runtime byte for byte");

    // From then on every frame has it, with no further upload.
    const int uploads = StandInGraphics::fill_uploads.load();
    for (int i = 0; i < 100; ++i) {
        const Fovs each(time += 11);
        const GameFrame game(time, each.fov);
        const FrameCheck check = End(game);
        Expect(check.fill && check.game_in_order && check.game_untouched, "The fill is in every frame once it is up");
    }
    Expect(uploads == 1 && StandInGraphics::fill_uploads.load() == 1,
           "A static fill is drawn and copied once, not per frame");

    // A frame with no stereo image of the game's (a loading screen's quad).
    const GameFrame loading(time += 11, fovs.fov);
    XrFrameEndInfo only_quad = loading.info;
    only_quad.layerCount = 1;
    only_quad.layers = &loading.layers[1];
    Expect(Peer::EndFrame(only_quad) == XR_SUCCESS, "A quad-only frame must end");
    const EndedFrame quad_frame = FrameRuntime::Ended().back();
    Expect(!quad_frame.first_is_projection && quad_frame.layers.front() == loading.layers[1] &&
               quad_frame.fill_index < 0,
           "The fill is left out of a frame without the game's stereo image");
    // A frame that blends with the room (passthrough): the margins are the
    // room there, and the fill stays out.
    {
        const Fovs room_fovs(time += 11);
        GameFrame room(time, room_fovs.fov);
        room.info.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_ALPHA_BLEND;
        const FrameCheck check = End(room);
        Expect(!check.fill && check.game_in_order && check.game_untouched,
               "The fill is left out of a frame whose environment blend mode is not opaque");
        const Fovs back_fovs(time += 11);
        const GameFrame back(time, back_fovs.fov);
        Expect(End(back).fill, "An opaque frame has it again");
    }
    Peer::StopFrames();
}

void TestFillIsInFrameGenerationsFrames() {
    const depthxr::CropSettings crop = WithFill(Edges(8.0, 15.0, 10.0, 0.0), depthxr::CropFillStyle::kVisor);
    Peer::Start(crop);
    Peer::StartFrames(true);
    Peer::Enumerate();
    XrTime time = 1000;
    EndUntil(time, [](const FrameCheck& check) { return check.fill && check.osd; }, "The fill and the OSD");

    // Frame Generation ends the runtime's frames on its presenter thread, two
    // or more per game frame, from output swapchains of its own, its fields
    // of view widened by edge fill. Each passes the same place the game's do.
    const XrSwapchain framegen_eyes = reinterpret_cast<XrSwapchain>(std::uintptr_t{0xA01});
    const Fovs cropped(time);
    XrFovf widened[2] = {cropped.fov[0], cropped.fov[1]};
    for (XrFovf& fov : widened) {
        fov.angleLeft -= 0.03f;
        fov.angleRight += 0.03f;
        fov.angleUp += 0.02f;
        fov.angleDown -= 0.02f;
    }
    const std::size_t before = FrameRuntime::Ended().size();
    std::string failure;
    std::thread presenter([&] {
        try {
            for (int i = 0; i < 60; ++i) {
                GameFrame generated(time + 5 * (i + 1), widened, framegen_eyes);
                // Each generated frame is made for a head pose of its own:
                // the fill takes that frame's (End checks it), so the runtime
                // moves the opening with Frame Generation's image.
                for (XrCompositionLayerProjectionView& view : generated.views) {
                    view.pose.orientation = {0.0f, std::sin(0.002f * i), 0.0f, std::cos(0.002f * i)};
                    view.pose.position.z -= 0.001f * static_cast<float>(i);
                }
                const FrameCheck check = End(generated, false);
                Expect(check.fill, "Every frame Frame Generation ends has the fill around its image");
                Expect(check.osd, "Every frame Frame Generation ends keeps the OSD last");
                Expect(check.game_in_order && check.game_untouched,
                       "Frame Generation's own layers go on as they are, between the two");
                Expect(std::memcmp(&check.ended.fill_views[0].fov, &kRuntimeFov[0], sizeof(XrFovf)) == 0,
                       "Around a widened image the fill still covers the runtime's whole field of view");
            }
        } catch (const std::exception& error) {
            failure = error.what();
        }
    });
    presenter.join();
    Expect(failure.empty(), failure);
    const std::vector<EndedFrame> ended = FrameRuntime::Ended();
    Expect(ended.size() == before + 60 && ended.back().thread != std::this_thread::get_id(),
           "The presenter's frames reached the runtime from its own thread");
    Expect(StandInGraphics::fill_uploads.load() == 1, "Generated frames reuse the picture already up");

    // Corner rounding changed in the app while Frame Generation runs: the
    // rounded picture is drawn once and goes up from the presenter's frames,
    // each of which keeps the fill meanwhile (the picture already up).
    depthxr::CropSettings rounded = crop;
    rounded.fill.rounding = 70.0;
    Peer::Reload(rounded);
    Expect(Peer::FillWanted() && Peer::State() == "pending", "Rounding the fill's corners is not a changed crop");
    std::thread rounding_presenter([&] {
        try {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            for (int i = 0; StandInGraphics::fill_uploads.load() < 2; ++i) {
                GameFrame generated(time + 5 * (61 + i), widened, framegen_eyes);
                const FrameCheck check = End(generated, false);
                Expect(check.fill && check.osd && check.game_in_order && check.game_untouched,
                       "Frame Generation's frames keep the fill while its rounded picture is drawn");
                Expect(std::memcmp(&check.ended.fill_views[0].fov, &kRuntimeFov[0], sizeof(XrFovf)) == 0,
                       "A rounded fill still covers the runtime's whole field of view");
                Expect(std::chrono::steady_clock::now() < deadline, "The rounded fill never went up");
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            for (int i = 0; i < 20; ++i) {
                GameFrame generated(time + 5 * (2000 + i), widened, framegen_eyes);
                Expect(End(generated, false).fill, "The rounded fill is in Frame Generation's frames");
            }
        } catch (const std::exception& error) {
            failure = error.what();
        }
    });
    rounding_presenter.join();
    Expect(failure.empty(), failure);
    Expect(StandInGraphics::fill_uploads.load() == 2, "The rounded picture is drawn and copied once");
    Peer::StopFrames();
}

void TestFillFollowsSettingsWhileTheGameRuns() {
    const depthxr::CropSettings crop = WithFill(Edges(10.0, 10.0, 10.0, 0.0));
    Peer::Start(crop);
    Peer::StartFrames(true);
    Peer::Enumerate();
    XrTime time = 1000;
    EndUntil(time, [](const FrameCheck& check) { return check.fill && check.osd; }, "The fill and the OSD");
    Expect(Peer::State() == "pending", "The crop is applied");

    // Turned off in the app: gone from the next frame, the OSD still there,
    // the crop itself untouched (its edges hold until the game restarts).
    depthxr::CropSettings changed = crop;
    changed.fill.enabled = false;
    Peer::Reload(changed);
    const FrameCheck off =
        EndUntil(time, [](const FrameCheck&) { return true; }, "A frame after the fill was turned off");
    Expect(!off.fill, "A fill turned off is not submitted, from the next frame on");
    const FrameCheck osd_only = EndUntil(
        time, [](const FrameCheck& check) { return check.osd; }, "The OSD after the fill was turned off");
    Expect(!osd_only.fill && osd_only.ended.layers.size() == 3, "The OSD goes on without the fill");
    Expect(Peer::State() == "pending" && !Peer::FillWanted(), "Turning the fill off does not touch the crop");
    ExpectFov(Peer::Locate(time)[0].fov, ExpectedCrop(crop, 0), "The game's views stay cropped");

    // Another style and tint: drawn again and shown, without a restart.
    changed.fill.enabled = true;
    changed.fill.style = depthxr::CropFillStyle::kHalo;
    changed.fill.tint = 0xFF4020;
    Peer::Reload(changed);
    EndUntil(
        time, [](const FrameCheck& check) { return check.fill && StandInGraphics::fill_uploads.load() == 2; },
        "The changed fill");
    Expect(Peer::State() == "pending", "A changed fill is not a changed crop: no restart is asked for");

    // The crop's own edges changed: the game keeps the ones it started with,
    // and so does the fill drawn against them.
    changed.top = 30.0;
    Peer::Reload(changed);
    const FrameCheck restart =
        EndUntil(time, [](const FrameCheck&) { return true; }, "A frame after the crop's edges changed");
    Expect(Peer::State() == "restart" && restart.fill && StandInGraphics::fill_uploads.load() == 2,
           "Changed edges wait for a restart; the fill stays as drawn for the edges in effect");

    // The suite switch: VectorXR adds nothing to the frame.
    Peer::Reload(changed, false);
    const FrameCheck suite_off =
        EndUntil(time, [](const FrameCheck&) { return true; }, "A frame with VectorXR switched off");
    Expect(!suite_off.fill && !suite_off.osd && suite_off.ended.layers.size() == 2,
           "With VectorXR switched off the runtime gets the game's layers alone");
    Peer::StopFrames();
}

void TestFillNeedsTheCropInEffect() {
    // A runtime that does not allow a changed field of view: no crop, so
    // nothing to fill, whatever the settings say.
    Peer::Start(WithFill(Edges(10.0, 10.0, 10.0, 0.0)), true, false);
    Peer::StartFrames(false);
    Peer::Enumerate();
    XrTime time = 1000;
    for (int i = 0; i < 30; ++i) {
        const Fovs fovs(time += 11);
        const GameFrame game(time, fovs.fov);
        const FrameCheck check = End(game);
        Expect(!check.fill && !check.osd && check.ended.layers.size() == 2 && check.game_untouched,
               "With the crop off the frame is the game's alone");
    }
    Expect(Peer::State() == "immutable" && !Peer::FillWanted() && FrameRuntime::FillSwapchain() == XR_NULL_HANDLE,
           "No crop, no fill, no swapchain");
    Peer::StopFrames();

    // Quadviews keeps the crop off, and the fill with it.
    Peer::Start(WithFill(Edges(10.0, 10.0, 10.0, 0.0)));
    Peer::Settings().quadviews.enabled = true;
    Peer::StartFrames(false);
    Peer::Enumerate();
    Expect(Peer::State() == "quadviews" && !Peer::FillWanted(), "Quadviews keeps the fill off with the crop");
    Peer::StopFrames();

    // A fill switched on with the crop's module off for the game.
    Peer::Start(WithFill(Edges(10.0, 10.0, 10.0, 0.0)), false);
    Peer::StartFrames(false);
    Peer::Enumerate();
    Expect(Peer::State() == "off" && !Peer::FillWanted(), "The fill is part of the crop: off with it");
    Peer::StopFrames();
}

void TestFillStopsForARuntimeThatRefusesIt() {
    const auto logs = std::filesystem::temp_directory_path() / "vectorxr-test-performance-crop";
    std::filesystem::create_directories(logs);
    Peer::LogTo(logs / "fill.log");
    Peer::Start(WithFill(Edges(10.0, 10.0, 10.0, 0.0)));
    Peer::StartFrames(false);
    Peer::Enumerate();
    XrTime time = 1000;
    EndUntil(time, [](const FrameCheck& check) { return check.fill; }, "The fill");
    const std::string on = Peer::Log();
    Expect(on.find("Performance Crop's fill: on (helmet)") != std::string::npos &&
               on.find("composition layer") != std::string::npos,
           "The log says the fill is on, and that it is a composition layer of VectorXR's own");

    // The game's own frame is one the runtime refuses, with the fill or
    // without: never retry xrEndFrame on the same begun frame (runtimes may
    // consume the begun frame on failure, audit 2.26b). Return the original
    // error, hold the fill out on the next frame, and if that frame is also
    // refused, do not blame the fill; keep it out until a frame is accepted.
    {
        FrameRuntime::end_result = XR_ERROR_POSE_INVALID;
        const std::size_t before = FrameRuntime::Ended().size();
        const Fovs fovs(time += 11);
        const GameFrame bad(time, fovs.fov);
        const FrameCheck failed = End(bad);
        const std::vector<EndedFrame> ended = FrameRuntime::Ended();
        Expect(failed.result == XR_ERROR_POSE_INVALID && ended.size() == before + 1 &&
                   ended[before].fill_index == 1,
               "A frame refused with the fill is not retried on the same begun frame");
        const Fovs next_fovs(time += 11);
        const GameFrame still_bad(time, next_fovs.fov);
        const FrameCheck again = End(still_bad);
        Expect(again.result == XR_ERROR_POSE_INVALID && !again.fill && FrameRuntime::Ended().size() == before + 2 &&
                   again.ended.layers.size() == 2 && again.ended.layers[0] == still_bad.layers[0] &&
                   again.ended.layers[1] == still_bad.layers[1],
               "The next frame goes without the fill with the game's layers as they are");
        FrameRuntime::end_result = XR_SUCCESS;
        const Fovs good_fovs(time += 11);
        const GameFrame good(time, good_fovs.fov);
        Expect(End(good).result == XR_SUCCESS, "The runtime takes a frame again");
        const FrameCheck back = EndUntil(time, [](const FrameCheck& check) { return check.fill; }, "The fill again");
        Expect(back.result == XR_SUCCESS && Peer::Log().find("is off for this session") == std::string::npos &&
                   Peer::Log().find("so the fill is not the cause") != std::string::npos,
               "The fill is back, and the log does not blame it");
    }

    // The runtime refuses the frame with the fill and accepts the following
    // frame without it: the failed frame's original error reaches the game
    // with no same-frame retry (audit 2.26b), and once the next frame succeeds
    // without the fill, the fill is disabled for the session.
    FrameRuntime::end_results = {XR_ERROR_LAYER_INVALID};
    const std::size_t before = FrameRuntime::Ended().size();
    const Fovs fovs(time += 11);
    const GameFrame refused(time, fovs.fov);
    const FrameCheck first = End(refused);
    {
        const std::vector<EndedFrame> ended = FrameRuntime::Ended();
        Expect(first.result == XR_ERROR_LAYER_INVALID && ended.size() == before + 1 &&
                   ended[before].fill_index == 1 && first.game_untouched,
               "A frame refused with the fill returns the original error without retrying the same frame");
    }
    for (int i = 0; i < 20; ++i) {
        const Fovs each(time += 11);
        const GameFrame game(time, each.fov);
        const std::size_t count = FrameRuntime::Ended().size();
        const FrameCheck check = End(game);
        Expect(check.result == XR_SUCCESS && !check.fill && check.ended.layers.size() == 2 && check.game_untouched &&
                   FrameRuntime::Ended().size() == count + 1,
               "After a refusal the runtime gets the game's layers alone, once, as without the fill");
    }
    Expect(Peer::Log().find("Performance Crop's fill is off for this session") != std::string::npos,
           "The log says the fill was taken out");
    ExpectFov(Peer::Locate(time)[0].fov, ExpectedCrop(Edges(10.0, 10.0, 10.0, 0.0), 0),
              "The crop itself goes on without its fill");
    Peer::StopFrames();
}

} // namespace

int main() {
    try {
        TestCropScalesRecommendationAndLocatedFov();
        TestCropNeedsMutableFov();
        TestCropOffWithQuadviewsAndConflictingLayers();
        for (const bool d3d12 : {false, true}) {
            Peer::quad_game_is_d3d12 = d3d12;
            TestCropWithQuadviews();
        }
        Peer::quad_game_is_d3d12 = false;
        TestCropIsRestartRequired();
        TestCropNeedsNoTracking();
        TestCropOutlastsTheSuiteSwitch();
        TestCropSizesAreRoundedAndLoggedOnce();
        TestCropComposesWithDepthAnchor();
        TestCropLeavesVisibilityMaskUnchanged();
        TestFillGoesAroundTheGamesImageAndTheOsdOver();
        TestFillIsInFrameGenerationsFrames();
        TestFillFollowsSettingsWhileTheGameRuns();
        TestFillNeedsTheCropInEffect();
        TestFillStopsForARuntimeThatRefusesIt();
    } catch (const std::exception& error) {
        std::cerr << "depthxr_performance_crop_tests failed: " << error.what() << '\n';
        return 1;
    }
    std::cout << "depthxr_performance_crop_tests passed\n";
    return 0;
}
