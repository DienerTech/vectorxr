#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

#include <openxr/openxr.h>

#include "depthxr/crop_fill.h"
#include "depthxr/osd_graphics.h"
#include "depthxr/osd_renderer.h"

namespace depthxr {

class Logger;
class GameContextLock;

// What the layer wants shown: Performance Crop is narrowing the game's field
// of view and its fill is on, with the fill's settings as they are now and
// the crop's edges as the game was given them.
struct CropFillState {
    bool active{false};
    CropFillSettings settings;
    CropSettings crop;
    // Active Depth convergence tangent shift when Depth Lock (depthAnchor) is
    // off; 0 when Depth is off or Depth Lock restores the submitted FOV.
    double convergence{0.0};
};

struct CropFillStatus {
    bool available{false}; // the session's graphics API can show it
    bool active{false};    // wanted (CropFillState::active)
    bool shown{false};     // in the last frame
    std::string message{"No VR session"};
    std::uint64_t rasters{0}, uploads{0}, frames{0};
};

// Performance Crop's fill as a composition layer of VectorXR's own, the way
// the OSD is one: a swapchain the layer creates through the runtime, a
// picture drawn on the CPU (crop_fill.h) and copied into it with the OSD's
// upload paths (Direct3D 11, Direct3D 12, Vulkan), and an
// XrCompositionLayerProjection that goes right AFTER the game's stereo
// projection in the frame's layer list, alpha-blended
// (XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT, premultiplied): the
// picture is transparent where the game's cropped image is and opaque in the
// margins the crop left. The game's projection stays the frame's layer 0, as
// runtimes and the layers below expect of the scene (reprojection, motion
// smoothing, foveation), and the game's own later layers (kneeboards, HUD
// quads) still lie over the picture. Nothing of the game's or the runtime's
// is patched, and the game's layers are passed on untouched.
//
// The layer names the SAME space and the same per-eye poses as the game's
// projection in that frame, with the runtime's uncropped fields of view: a
// runtime reprojects both alike, so the opening stays on the game's image
// whatever the head does between the frame's render and its display, in
// Frame Generation's frames too (their projection carries the poses they
// were made for). It has no depth. The picture is drawn again only when the
// settings or the headset's fields of view change; between changes a frame
// costs a lock and a few comparisons, and the last released image is shown
// again. (notes/v021/visor-fill.md has the alternatives weighed.)
class CropFillRenderer {
  public:
    // Each eye's picture. Four times twice the width is a multiple of 256
    // (Direct3D 12's row pitch).
    static constexpr int kEyeWidth = 1280;
    static constexpr int kEyeHeight = 1280;
    // A PNG is halved until it is no larger: about the texels the picture
    // spreads it over.
    static constexpr int kMaxImageSide = 2048;

    // Reads the PNG at a UTF-8 path, on the renderer's worker thread.
    using ImageLoader = std::function<bool(const std::string& path, CropFillImage& image, std::string& error)>;
    using LocateViewsFn = std::function<XrResult(XrSession, const XrViewLocateInfo*, XrViewState*, std::uint32_t,
                                                 std::uint32_t*, XrView*)>;

    CropFillRenderer();
    ~CropFillRenderer();

    void Initialize(XrSession session, const void* binding_chain, std::uint32_t max_layers, OsdDispatch api,
                    LocateViewsFn locate_views, Logger* logger);
    // With the upload path given (tests stand one in); none, with why, for a
    // graphics API the fill cannot draw on.
    void Initialize(XrSession session, std::unique_ptr<OsdGraphics> graphics, std::string unsupported,
                    std::uint32_t max_layers, OsdDispatch api, LocateViewsFn locate_views, Logger* logger);
    void SetImageLoader(ImageLoader loader);
    // Before the first frame (tests draw smaller pictures).
    void SetEyeSize(int width, int height);
    void Configure(const CropFillState& state);
    // The fill's layer for a frame about to go to the runtime, to be put
    // right after the frame's layer `*after` (the game's stereo projection),
    // or none. Not for a frame whose environment blend mode is not opaque
    // (the margins are the room there). `other_layers` is what else VectorXR adds
    // (the OSD), for the runtime's layer limit. Called where the OSD's is: on
    // the application's end-frame thread or Frame Generation's presenter
    // thread. Makes runtime calls (the views' location; swapchain images when
    // a new picture goes up) under the renderer's lock; Direct3D 11 takes the
    // game's device's lock first while a picture is waiting (GameContextLock).
    // The layer stays valid until the next call or Shutdown.
    const XrCompositionLayerBaseHeader* Layer(const XrFrameEndInfo& info, bool should_render,
                                              std::uint32_t other_layers, std::uint32_t* after = nullptr);
    // The runtime's answer to an xrEndFrame that carried the layer. True: the
    // error is one the layer may have caused (errors of the frame's timing or
    // order, or of the session, are not). Call DeferCheckAfterFailure so the
    // fill is held out on the following frame rather than retrying xrEndFrame
    // on the same begun frame (runtimes may consume the begun frame on a failed
    // xrEndFrame, audit 2.26b).
    bool SubmissionResult(XrResult result);
    // Holds the fill out starting on the next frame after `with_fill` failed;
    // the next SubmittedWithout result attributes the failure to the fill
    // (succeeded without it) or to the application's frames (failed either way).
    void DeferCheckAfterFailure(XrResult with_fill);
    // The answer to a frame without the layer after `with_fill` failed.
    // Accepted: the runtime refuses the fill, which is off for the session.
    // Refused again: not the fill's doing; it stays out until a frame is
    // accepted without it (SubmittedWithout).
    void RetryResult(XrResult with_fill, XrResult without_fill);
    // The answer to a frame that went without the layer (every frame may be
    // told; it costs nothing unless the fill is being held back).
    void SubmittedWithout(XrResult result);
    // At most one new picture is asked of the drawing thread in this long
    // (a slider being dragged in the app saves many settings a second; each
    // picture is a 13 MB copy on the frame's thread). Tests set 0.
    void SetRedrawInterval(std::chrono::milliseconds interval);
    void Shutdown();
    CropFillStatus Status() const;

  private:
    struct Request {
        CropFillSettings settings;
        CropFillGeometry geometry;
        XrFovf fovs[2]{};
        int eye_width{0}, eye_height{0};
        bool rgba{false};
        std::uint64_t generation{0};
    };
    struct Result {
        CropFillBitmap bitmap;
        CropFillGeometry geometry;
        XrFovf fovs[2]{};
        std::uint64_t generation{0};
        bool failed{false};
        std::string error;
        double milliseconds{0.0};
    };

    void ShutdownLocked();
    bool UsableLocked() const;
    bool CreateResourcesLocked();
    void LocateLocked(XrTime display_time);
    void UpdateGeometryLocked();
    void FailLocked(const std::string& operation, XrResult result);
    void RetryResultLocked(XrResult with_fill, XrResult without_fill);
    void Worker();

    const std::unique_ptr<GameContextLock> context_lock_;
    mutable std::mutex mutex_;
    XrSession session_{XR_NULL_HANDLE};
    XrSwapchain swapchain_{XR_NULL_HANDLE};
    XrSpace space_{XR_NULL_HANDLE};
    std::unique_ptr<OsdGraphics> graphics_;
    OsdDispatch api_;
    LocateViewsFn locate_views_;
    std::uint32_t max_layers_{0};
    Logger* logger_{nullptr};
    int eye_width_{kEyeWidth}, eye_height_{kEyeHeight};
    bool rgba_{false}, failed_{false};
    CropFillState state_;
    // The eyes as the runtime last located them in the VIEW space.
    bool located_{false};
    XrFovf located_fovs_[2]{};
    XrPosef located_poses_[2]{};
    std::uint32_t frames_since_locate_{0};
    CropFillGeometry geometry_;
    // Advanced by each change that needs a new picture (settings, fields of
    // view); what was asked of the worker, what is in the swapchain, and what
    // could not be drawn (an unreadable PNG).
    std::uint64_t wanted_generation_{1}, requested_generation_{0}, shown_generation_{0}, failed_generation_{0};
    XrFovf shown_fovs_[2]{};
    std::optional<Result> upload_;
    std::optional<std::uint32_t> acquired_;
    bool acquired_waited_{false};
    bool layer_limit_logged_{false}, shown_logged_{false}, blend_logged_{false}, held_logged_{false};
    // A frame failed with the fill and without it: not the fill's doing. It
    // stays out until a frame without it is accepted.
    std::atomic<bool> held_back_{false};
    // Set by DeferCheckAfterFailure; judged on the next SubmittedWithout call.
    std::optional<XrResult> pending_refusal_;
    std::chrono::milliseconds redraw_interval_{250};
    std::chrono::steady_clock::time_point last_request_{};
    bool requested_once_{false};
    CropFillStatus status_;
    XrCompositionLayerProjection projection_{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    XrCompositionLayerProjectionView views_[2]{};

    // The worker draws; OpenXR and the graphics upload stay on the thread
    // that ends frames, which never waits for a drawing.
    std::thread worker_;
    std::mutex worker_mutex_;
    std::condition_variable worker_wake_;
    bool worker_stop_{false};
    std::optional<Request> request_;
    std::optional<Result> result_;
    bool in_flight_{false};
    ImageLoader image_loader_;
    // A finished picture waits (result_ or upload_): read without a lock.
    std::atomic<bool> picture_waiting_{false};
};

} // namespace depthxr
