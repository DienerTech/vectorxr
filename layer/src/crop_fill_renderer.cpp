#include <windows.h>
#include <d3d11.h>

#include "depthxr/crop_fill_renderer.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <new>
#include <utility>

#include "depthxr/game_context_lock.h"
#include "depthxr/logger.h"

namespace depthxr {
namespace {

using Clock = std::chrono::steady_clock;

// The eyes are located again this often (frames): an IPD or a runtime setting
// changed while the game runs. Between, a frame makes no runtime call.
constexpr std::uint32_t kLocateInterval = 90;
std::string ResultText(XrResult result) { return "XrResult=" + std::to_string(static_cast<int>(result)); }

// The game's own stereo image in the frame (its first two-view projection):
// the fill belongs around it, and around nothing else (a loading screen's
// quad, a frame without layers).
const XrCompositionLayerProjection* StereoProjection(const XrFrameEndInfo& info, std::uint32_t& index) {
    for (std::uint32_t i = 0; info.layers && i < info.layerCount; ++i) {
        const XrCompositionLayerBaseHeader* layer = info.layers[i];
        if (!layer || layer->type != XR_TYPE_COMPOSITION_LAYER_PROJECTION) continue;
        const auto* projection = reinterpret_cast<const XrCompositionLayerProjection*>(layer);
        if (projection->viewCount == 2 && projection->views && projection->space != XR_NULL_HANDLE) {
            index = i;
            return projection;
        }
    }
    return nullptr;
}

bool UsableFov(const XrFovf& fov) {
    constexpr float kLimit = 1.55f; // under a right angle: the tangent is finite
    return std::isfinite(fov.angleLeft) && std::isfinite(fov.angleRight) && std::isfinite(fov.angleUp) &&
           std::isfinite(fov.angleDown) && fov.angleRight > fov.angleLeft && fov.angleUp > fov.angleDown &&
           std::abs(fov.angleLeft) < kLimit && std::abs(fov.angleRight) < kLimit && std::abs(fov.angleUp) < kLimit &&
           std::abs(fov.angleDown) < kLimit;
}

bool SameEdges(const CropSettings& lhs, const CropSettings& rhs) {
    return lhs.top == rhs.top && lhs.bottom == rhs.bottom && lhs.outer == rhs.outer && lhs.inner == rhs.inner;
}

} // namespace

CropFillRenderer::CropFillRenderer() : context_lock_(std::make_unique<GameContextLock>()) {}

CropFillRenderer::~CropFillRenderer() { Shutdown(); }

void CropFillRenderer::Initialize(XrSession session, const void* binding_chain, std::uint32_t max_layers,
                                  OsdDispatch api, LocateViewsFn locate_views, Logger* logger) {
    std::string error;
    std::unique_ptr<OsdGraphics> graphics = CreateOsdGraphics(binding_chain, error);
    Initialize(session, std::move(graphics), std::move(error), max_layers, api, std::move(locate_views), logger);
}

void CropFillRenderer::Initialize(XrSession session, std::unique_ptr<OsdGraphics> graphics, std::string unsupported,
                                  std::uint32_t max_layers, OsdDispatch api, LocateViewsFn locate_views,
                                  Logger* logger) {
    std::scoped_lock lock(mutex_);
    ShutdownLocked();
    session_ = session;
    max_layers_ = max_layers;
    api_ = api;
    locate_views_ = std::move(locate_views);
    logger_ = logger;
    graphics_ = std::move(graphics);
    if (graphics_) {
        graphics_->SetTextureSize(eye_width_ * 2, eye_height_);
    }
    context_lock_->Set(graphics_ ? graphics_->D3D11Device() : nullptr);
    const bool active = state_.active;
    status_ = {};
    status_.active = active;
    status_.available = graphics_ != nullptr;
    status_.message = graphics_ ? "Off" : unsupported.empty() ? "The graphics API is not supported" : unsupported;
}

void CropFillRenderer::SetImageLoader(ImageLoader loader) {
    std::scoped_lock lock(worker_mutex_);
    image_loader_ = std::move(loader);
}

void CropFillRenderer::SetEyeSize(int width, int height) {
    std::scoped_lock lock(mutex_);
    eye_width_ = width;
    eye_height_ = height;
    if (graphics_ && swapchain_ == XR_NULL_HANDLE) {
        graphics_->SetTextureSize(width * 2, height);
    }
}

void CropFillRenderer::Configure(const CropFillState& state) {
    std::scoped_lock lock(mutex_);
    const bool same_picture = SameCropFillSettings(state.settings, state_.settings) &&
                              SameEdges(state.crop, state_.crop) &&
                              std::abs(state.convergence - state_.convergence) <= 1e-6;
    state_ = state;
    status_.active = state.active;
    if (!state.active) {
        status_.shown = false;
        if (status_.available) {
            status_.message = "Off";
        }
    }
    if (!same_picture) {
        ++wanted_generation_;
        UpdateGeometryLocked();
    }
}

void CropFillRenderer::UpdateGeometryLocked() {
    if (!located_) {
        return;
    }
    CropFillGeometry geometry;
    for (std::uint32_t i = 0; i < 2; ++i) {
        CropFillEye& eye = geometry.eyes[i];
        eye.native = {located_fovs_[i].angleLeft, located_fovs_[i].angleRight, located_fovs_[i].angleUp,
                      located_fovs_[i].angleDown};
        eye.crop = CropFractionsForEye(state_.crop, i);
        eye.orientation_x = located_poses_[i].orientation.x;
        eye.orientation_y = located_poses_[i].orientation.y;
        eye.orientation_z = located_poses_[i].orientation.z;
        eye.orientation_w = located_poses_[i].orientation.w;
        eye.convergence_shift = (i == 0) ? state_.convergence : -state_.convergence;
    }
    if (!SameCropFillGeometry(geometry, geometry_)) {
        geometry_ = geometry;
        ++wanted_generation_;
    }
}

void CropFillRenderer::LocateLocked(XrTime display_time) {
    frames_since_locate_ = 0;
    if (!locate_views_ || space_ == XR_NULL_HANDLE) {
        return;
    }
    XrViewLocateInfo info{XR_TYPE_VIEW_LOCATE_INFO};
    info.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    info.displayTime = display_time;
    info.space = space_;
    XrViewState view_state{XR_TYPE_VIEW_STATE};
    XrView views[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
    std::uint32_t count = 0;
    const XrResult result = locate_views_(session_, &info, &view_state, 2, &count, views);
    constexpr XrViewStateFlags valid = XR_VIEW_STATE_ORIENTATION_VALID_BIT | XR_VIEW_STATE_POSITION_VALID_BIT;
    // A runtime without a pose yet leaves the views as they were (zeroed
    // here): the last good ones, if any, stay.
    if (XR_FAILED(result) || count != 2 || (view_state.viewStateFlags & valid) != valid || !UsableFov(views[0].fov) ||
        !UsableFov(views[1].fov)) {
        return;
    }
    for (std::uint32_t i = 0; i < 2; ++i) {
        located_fovs_[i] = views[i].fov;
        located_poses_[i] = views[i].pose;
    }
    const bool first = !located_;
    located_ = true;
    if (first) {
        geometry_ = {};
        geometry_.eyes[0].native.angle_right = -1.0; // never equal to a located eye
    }
    UpdateGeometryLocked();
}

void CropFillRenderer::FailLocked(const std::string& operation, XrResult result) {
    failed_ = true;
    status_.shown = false;
    status_.message = operation + " failed (" + ResultText(result) + ")";
    if (logger_) {
        logger_->Error("Performance Crop's fill is off for this session: " + operation + " failed (" +
                       ResultText(result) + "). The cropped area stays black.");
    }
}

bool CropFillRenderer::CreateResourcesLocked() {
    if (!api_.formats || !api_.create || !api_.images || !api_.acquire || !api_.wait || !api_.release ||
        !api_.destroy || !api_.create_space || !api_.destroy_space || !locate_views_) {
        FailLocked("its OpenXR calls", XR_ERROR_FUNCTION_UNSUPPORTED);
        return false;
    }
    std::uint32_t count = 0;
    XrResult result = api_.formats(session_, 0, &count, nullptr);
    if (XR_FAILED(result) || !count) {
        FailLocked("xrEnumerateSwapchainFormats", result);
        return false;
    }
    std::vector<std::int64_t> formats(count);
    result = api_.formats(session_, count, &count, formats.data());
    if (XR_FAILED(result)) {
        FailLocked("xrEnumerateSwapchainFormats", result);
        return false;
    }
    // The runtime's first sRGB format the upload paths write, as the OSD picks.
    std::int64_t format = 0;
    const std::vector<std::int64_t> supported = graphics_->Formats();
    for (const std::int64_t candidate : formats) {
        if (std::find(supported.begin(), supported.end(), candidate) != supported.end()) {
            format = candidate;
            break;
        }
    }
    if (!format) {
        FailLocked("choosing an sRGB swapchain format", XR_ERROR_SWAPCHAIN_FORMAT_UNSUPPORTED);
        return false;
    }
    rgba_ = graphics_->Rgba(format);
    graphics_->SetTextureSize(eye_width_ * 2, eye_height_);
    XrSwapchainCreateInfo create{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    create.usageFlags = XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT | XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
    create.format = format;
    create.sampleCount = 1;
    create.width = static_cast<std::uint32_t>(eye_width_ * 2);
    create.height = static_cast<std::uint32_t>(eye_height_);
    create.faceCount = 1;
    create.arraySize = 1;
    create.mipCount = 1;
    result = api_.create(session_, &create, &swapchain_);
    if (XR_FAILED(result)) {
        swapchain_ = XR_NULL_HANDLE;
        FailLocked("xrCreateSwapchain", result);
        return false;
    }
    std::string error;
    if (!graphics_->Images(swapchain_, api_, error)) {
        FailLocked(error, XR_ERROR_GRAPHICS_DEVICE_INVALID);
        return false;
    }
    XrReferenceSpaceCreateInfo space{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
    space.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
    space.poseInReferenceSpace.orientation.w = 1.0f;
    result = api_.create_space(session_, &space, &space_);
    if (XR_FAILED(result)) {
        space_ = XR_NULL_HANDLE;
        FailLocked("xrCreateReferenceSpace (VIEW)", result);
        return false;
    }
    return true;
}

bool CropFillRenderer::UsableLocked() const {
    return state_.active && graphics_ && session_ != XR_NULL_HANDLE && !failed_;
}

const XrCompositionLayerBaseHeader* CropFillRenderer::Layer(const XrFrameEndInfo& info, bool should_render,
                                                           std::uint32_t other_layers, std::uint32_t* after) {
    // Direct3D 11: the upload runs on the game's immediate context, under
    // mutex_. The device's lock comes first, holding none of the renderer's
    // (GameContextLock), and only for a frame that has a picture to copy.
    GameContextHold context_hold;
    // Whether this frame may copy a picture: always, but on Direct3D 11 only
    // once the device's lock was asked for. A picture the drawing thread
    // finishes after that was decided waits for the next frame, which asks.
    bool may_upload = true;
    std::unique_lock lock(mutex_);
    status_.shown = false;
    if (!UsableLocked()) {
        return nullptr;
    }
    if (context_lock_->Active()) {
        may_upload = false;
        if (picture_waiting_.load(std::memory_order_acquire)) {
            lock.unlock();
            context_hold = context_lock_->Hold();
            lock.lock();
            may_upload = true;
            if (!UsableLocked()) {
                return nullptr;
            }
        }
    }
    if (held_back_.load(std::memory_order_acquire)) {
        status_.message = "Left out while the runtime refuses the game's frames";
        return nullptr;
    }
    if (info.environmentBlendMode != XR_ENVIRONMENT_BLEND_MODE_OPAQUE) {
        // Passthrough: what the crop left is the room, not black.
        status_.message = "Not shown while the game blends its image with the room";
        if (!blend_logged_ && logger_) {
            blend_logged_ = true;
            logger_->Info("Performance Crop's fill is left out of frames whose environment blend mode is not opaque "
                          "(mode " + std::to_string(static_cast<int>(info.environmentBlendMode)) +
                          "): the cropped area shows the room there.");
        }
        return nullptr;
    }
    std::uint32_t game_index = 0;
    const XrCompositionLayerProjection* game = should_render ? StereoProjection(info, game_index) : nullptr;
    if (!game) {
        status_.message = "Waiting for the game's stereo image";
        return nullptr;
    }
    if (info.layerCount + other_layers >= max_layers_) {
        status_.message = "The runtime's composition layer limit is reached";
        if (!layer_limit_logged_ && logger_) {
            layer_limit_logged_ = true;
            logger_->Info("Performance Crop's fill is left out of frames with " + std::to_string(info.layerCount) +
                          " layers: the runtime takes " + std::to_string(max_layers_) + " at most.");
        }
        return nullptr;
    }
    if (swapchain_ == XR_NULL_HANDLE && !CreateResourcesLocked()) {
        return nullptr;
    }
    if (!located_ || ++frames_since_locate_ >= kLocateInterval) {
        LocateLocked(info.displayTime);
    }
    if (!located_) {
        status_.message = "Waiting for the headset's views";
        return nullptr;
    }

    // Take a finished picture, ask for the next. The worker holds its mutex
    // only to hand over, and this thread does not wait for it.
    {
        std::unique_lock worker_lock(worker_mutex_, std::try_to_lock);
        if (worker_lock.owns_lock()) {
            if (result_) {
                Result result = std::move(*result_);
                result_.reset();
                in_flight_ = false;
                ++status_.rasters;
                if (result.failed) {
                    // Of settings since changed: the next is asked for below.
                    if (result.generation != wanted_generation_) {
                        result.failed = false;
                    }
                }
                if (result.generation <= shown_generation_) {
                    // Older than the picture up.
                } else if (result.failed) {
                    failed_generation_ = result.generation;
                    if (logger_) {
                        logger_->Error("Performance Crop's fill is not shown: " + result.error +
                                       ". The cropped area stays black.");
                    }
                } else if (!result.bitmap.pixels.empty()) {
                    // Shown even when the settings changed again meanwhile
                    // (a slider being dragged): the picture follows a few
                    // times a second, and the last settings' comes last.
                    upload_ = std::move(result);
                }
            }
            // One picture at a time, and no more than a few a second: a
            // slider dragged in the app changes the settings many times a
            // second, and each picture is a large copy on this thread. The
            // settings as they are when the next one is due are drawn.
            const Clock::time_point now = Clock::now();
            const bool due = !requested_once_ || now - last_request_ >= redraw_interval_;
            if (!in_flight_ && requested_generation_ != wanted_generation_ && due) {
                last_request_ = now;
                requested_once_ = true;
                bool started = worker_.joinable();
                if (!started) {
                    try {
                        worker_ = std::thread([this] { Worker(); });
                        started = true;
                    } catch (...) {
                        FailLocked("starting its drawing thread", XR_ERROR_OUT_OF_MEMORY);
                    }
                }
                if (started) {
                    Request request;
                    request.settings = state_.settings;
                    request.geometry = geometry_;
                    for (std::uint32_t i = 0; i < 2; ++i) {
                        const ViewFov outer = CropFillOuterFov(geometry_.eyes[i]);
                        request.fovs[i] = XrFovf{static_cast<float>(outer.angle_left),
                                                 static_cast<float>(outer.angle_right),
                                                 static_cast<float>(outer.angle_up),
                                                 static_cast<float>(outer.angle_down)};
                    }
                    request.eye_width = eye_width_;
                    request.eye_height = eye_height_;
                    request.rgba = rgba_;
                    request.generation = wanted_generation_;
                    request_ = std::move(request);
                    requested_generation_ = wanted_generation_;
                    in_flight_ = true;
                    worker_wake_.notify_one();
                }
            }
            picture_waiting_.store(result_.has_value() || upload_.has_value(), std::memory_order_release);
        }
    }
    if (failed_) {
        return nullptr;
    }

    // A picture that cannot go up this frame (the image is in use, the last
    // copy is not finished) keeps its acquired image for the next frame; the
    // picture already up, if any, is shown meanwhile.
    if (upload_ && may_upload) {
        bool pending = false;
        if (!acquired_) {
            XrSwapchainImageAcquireInfo acquire{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
            std::uint32_t index = 0;
            const XrResult result = api_.acquire(swapchain_, &acquire, &index);
            if (XR_FAILED(result)) {
                FailLocked("xrAcquireSwapchainImage", result);
                return nullptr;
            }
            acquired_ = index;
            acquired_waited_ = false;
        }
        if (!acquired_waited_) {
            XrSwapchainImageWaitInfo wait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
            wait.timeout = 0;
            const XrResult result = api_.wait(swapchain_, &wait);
            if (result == XR_TIMEOUT_EXPIRED) {
                pending = true;
            } else if (result != XR_SUCCESS && result != XR_SESSION_LOSS_PENDING) {
                FailLocked("xrWaitSwapchainImage", result);
                return nullptr;
            } else {
                acquired_waited_ = true;
            }
        }
        if (!pending) {
            std::string error;
            const OsdUpload uploaded = graphics_->UploadRows(*acquired_, upload_->bitmap.pixels.data(),
                                                             upload_->bitmap.eye_height, error);
            if (uploaded == OsdUpload::Failed) {
                FailLocked(error, XR_ERROR_GRAPHICS_DEVICE_INVALID);
                return nullptr;
            }
            if (uploaded == OsdUpload::Complete) {
                XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
                const XrResult result = api_.release(swapchain_, &release);
                if (XR_FAILED(result)) {
                    FailLocked("xrReleaseSwapchainImage", result);
                    return nullptr;
                }
                acquired_.reset();
                acquired_waited_ = false;
                shown_generation_ = upload_->generation;
                shown_fovs_[0] = upload_->fovs[0];
                shown_fovs_[1] = upload_->fovs[1];
                ++status_.uploads;
                if (logger_) {
                    const std::string line =
                        "Performance Crop's fill: a " + std::to_string(eye_width_) + "x" + std::to_string(eye_height_) +
                        " picture per eye (" + std::string(CropFillStyleName(state_.settings.style)) + ", " +
                        graphics_->Name() + ") drawn in " + std::to_string(static_cast<int>(upload_->milliseconds)) +
                        " ms is in its swapchain.";
                    if (!shown_logged_) {
                        shown_logged_ = true;
                        logger_->Info(line + " It is submitted as VectorXR's own composition layer right after the "
                                             "game's projection, alpha-blended with an opening where the game's "
                                             "image is, in the game's own space and eye poses with the runtime's "
                                             "uncropped fields of view.");
                    } else {
                        logger_->Debug(line);
                    }
                }
                upload_.reset();
                picture_waiting_.store(false, std::memory_order_release);
            }
        }
    }
    if (shown_generation_ == 0) {
        status_.message = "Drawing the picture";
        return nullptr;
    }
    if (failed_generation_ == wanted_generation_) {
        status_.message = "The picture could not be read";
        return nullptr;
    }

    projection_ = {XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    // Over the game's image, blended by the picture's alpha (premultiplied:
    // no XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT), which is 0 where
    // that image is.
    projection_.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    // The game's own space and eye poses of this frame: whatever the runtime
    // does to the game's projection between its render and its display
    // (reprojection, motion smoothing, a generated frame's pose) it does to
    // this one alike, so the opening stays on the game's image.
    projection_.space = game->space;
    projection_.viewCount = 2;
    projection_.views = views_;
    for (std::uint32_t i = 0; i < 2; ++i) {
        views_[i] = {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW};
        // With the (uncropped) field of view the picture in the swapchain
        // was drawn for, about the same eye orientation the game's cropped
        // one is about.
        views_[i].pose = game->views[i].pose;
        views_[i].fov = shown_fovs_[i];
        views_[i].subImage.swapchain = swapchain_;
        views_[i].subImage.imageRect.offset = {static_cast<std::int32_t>(i) * eye_width_, 0};
        views_[i].subImage.imageRect.extent = {eye_width_, eye_height_};
        views_[i].subImage.imageArrayIndex = 0;
    }
    ++status_.frames;
    status_.shown = true;
    status_.message = "Shown";
    if (after) {
        *after = game_index;
    }
    return reinterpret_cast<const XrCompositionLayerBaseHeader*>(&projection_);
}

bool CropFillRenderer::SubmissionResult(XrResult result) {
    if (XR_SUCCEEDED(result)) {
        return false;
    }
    // The frame's pacing or the session, not a layer: the game gets the
    // runtime's answer as it is.
    return result != XR_ERROR_CALL_ORDER_INVALID && result != XR_ERROR_TIME_INVALID &&
           result != XR_ERROR_SESSION_NOT_RUNNING && result != XR_ERROR_SESSION_LOST &&
           result != XR_ERROR_INSTANCE_LOST && result != XR_ERROR_FUNCTION_UNSUPPORTED &&
           result != XR_ERROR_ENVIRONMENT_BLEND_MODE_UNSUPPORTED;
}

void CropFillRenderer::DeferCheckAfterFailure(XrResult with_fill) {
    std::scoped_lock lock(mutex_);
    if (failed_) {
        return;
    }
    pending_refusal_ = with_fill;
    status_.shown = false;
    held_back_.store(true, std::memory_order_release);
}

void CropFillRenderer::RetryResult(XrResult with_fill, XrResult without_fill) {
    std::scoped_lock lock(mutex_);
    RetryResultLocked(with_fill, without_fill);
}

void CropFillRenderer::RetryResultLocked(XrResult with_fill, XrResult without_fill) {
    if (failed_) {
        held_back_.store(false, std::memory_order_release);
        return;
    }
    if (XR_SUCCEEDED(without_fill)) {
        // Accepted without it: the runtime refuses the fill.
        FailLocked("xrEndFrame with the fill's layer in the frame (the same frame was accepted without it)",
                   with_fill);
        held_back_.store(false, std::memory_order_release);
        return;
    }
    // Refused either way: the game's frame, not the fill.
    held_back_.store(true, std::memory_order_release);
    status_.shown = false;
    if (!held_logged_ && logger_) {
        held_logged_ = true;
        logger_->Info("Performance Crop's fill: the runtime refused a frame with it (" + ResultText(with_fill) +
                      ") and without it (" + ResultText(without_fill) +
                      "), so the fill is not the cause; it is left out until the runtime accepts a frame again.");
    }
}

void CropFillRenderer::SubmittedWithout(XrResult result) {
    if (!held_back_.load(std::memory_order_acquire)) {
        return;
    }
    std::scoped_lock lock(mutex_);
    if (!held_back_.load(std::memory_order_acquire)) {
        return;
    }
    if (pending_refusal_.has_value()) {
        const XrResult with_fill = *pending_refusal_;
        pending_refusal_.reset();
        RetryResultLocked(with_fill, result);
        return;
    }
    if (XR_SUCCEEDED(result)) {
        held_back_.store(false, std::memory_order_release);
    }
}

void CropFillRenderer::SetRedrawInterval(std::chrono::milliseconds interval) {
    std::scoped_lock lock(mutex_);
    redraw_interval_ = interval;
}

void CropFillRenderer::Worker() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    for (;;) {
        Request request;
        ImageLoader loader;
        {
            std::unique_lock lock(worker_mutex_);
            worker_wake_.wait(lock, [this] { return worker_stop_ || request_.has_value(); });
            if (worker_stop_) {
                return;
            }
            request = std::move(*request_);
            request_.reset();
            loader = image_loader_;
        }
        const auto start = Clock::now();
        Result result;
        result.geometry = request.geometry;
        result.fovs[0] = request.fovs[0];
        result.fovs[1] = request.fovs[1];
        result.generation = request.generation;
        // What a drawing that threw hands back: the failure, nothing half drawn.
        const auto failed_result = [&](std::string why) {
            Result failure;
            failure.geometry = request.geometry;
            failure.fovs[0] = request.fovs[0];
            failure.fovs[1] = request.fovs[1];
            failure.generation = request.generation;
            failure.failed = true;
            failure.error = std::move(why);
            return failure;
        };
        try {
            CropFillImage image;
            const CropFillImage* picture = nullptr;
            if (request.settings.style == CropFillStyle::kImage) {
                std::string error;
                if (request.settings.image_path.empty()) {
                    result.failed = true;
                    result.error = "no PNG is chosen for it";
                } else if (!loader || !loader(request.settings.image_path, image, error) || !image.Valid()) {
                    result.failed = true;
                    result.error = "the PNG " + request.settings.image_path + " could not be read" +
                                   (error.empty() ? std::string() : " (" + error + ")");
                } else {
                    image = ShrinkCropFillImage(std::move(image), kMaxImageSide);
                    picture = &image;
                }
            }
            if (!result.failed) {
                result.bitmap = RasterizeCropFill(request.settings, request.geometry, picture, request.eye_width,
                                                  request.eye_height, request.rgba);
            }
        } catch (const std::bad_alloc&) {
            result = failed_result("not enough memory to draw it");
        } catch (const std::exception& failure) {
            // A path Windows cannot take, a loader that throws: nothing may
            // leave this thread, which would end the game.
            result = failed_result(std::string("drawing it failed (") + failure.what() + ")");
        } catch (...) {
            result = failed_result("drawing it failed");
        }
        result.milliseconds = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
        {
            std::scoped_lock lock(worker_mutex_);
            result_ = std::move(result);
        }
        picture_waiting_.store(true, std::memory_order_release);
    }
}

void CropFillRenderer::ShutdownLocked() {
    {
        std::scoped_lock lock(worker_mutex_);
        worker_stop_ = true;
    }
    worker_wake_.notify_one();
    if (worker_.joinable()) {
        worker_.join();
    }
    {
        std::scoped_lock lock(worker_mutex_);
        worker_stop_ = false;
        request_.reset();
        result_.reset();
    }
    in_flight_ = false;
    picture_waiting_.store(false, std::memory_order_release);
    upload_.reset();
    if (graphics_) {
        graphics_->Reset();
    }
    if (swapchain_ != XR_NULL_HANDLE && api_.destroy) {
        api_.destroy(swapchain_);
    }
    if (space_ != XR_NULL_HANDLE && api_.destroy_space) {
        api_.destroy_space(space_);
    }
    graphics_.reset();
    context_lock_->Set(nullptr);
    swapchain_ = XR_NULL_HANDLE;
    space_ = XR_NULL_HANDLE;
    session_ = XR_NULL_HANDLE;
    // The runtime's functions go with the session they were given for: the
    // runtime's DLL can be unloaded after its instance, and the next
    // session's Initialize brings that instance's.
    api_ = {};
    locate_views_ = nullptr;
    acquired_.reset();
    acquired_waited_ = false;
    failed_ = false;
    located_ = false;
    frames_since_locate_ = 0;
    geometry_ = {};
    requested_generation_ = 0;
    shown_generation_ = 0;
    failed_generation_ = 0;
    layer_limit_logged_ = false;
    shown_logged_ = false;
    blend_logged_ = false;
    held_logged_ = false;
    held_back_.store(false, std::memory_order_release);
    pending_refusal_.reset();
    requested_once_ = false;
    const bool active = state_.active;
    status_ = {};
    status_.active = active;
}

void CropFillRenderer::Shutdown() {
    std::scoped_lock lock(mutex_);
    ShutdownLocked();
}

CropFillStatus CropFillRenderer::Status() const {
    std::scoped_lock lock(mutex_);
    return status_;
}

} // namespace depthxr
