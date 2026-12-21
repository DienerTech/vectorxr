#include "depthxr/openxr_layer.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <thread>

namespace {
void Expect(bool value, const char* message) { if (!value) throw std::runtime_error(message); }
template<class T> T Handle(uintptr_t n) { return reinterpret_cast<T>(n); }
const auto instance = Handle<XrInstance>(1);
const auto session = Handle<XrSession>(2);
const auto action_set = Handle<XrActionSet>(3);
const auto view = Handle<XrSpace>(4);
const auto local = Handle<XrSpace>(5);
constexpr XrPath eye_profile = 65, eye_pose = 66, eye_user = 67;
XrAction next_action = Handle<XrAction>(10);
XrSpace next_space = Handle<XrSpace>(20);
XrResult mutation_result = XR_SUCCESS, locate_result = XR_SUCCESS;
XrSpaceLocationFlags flags = 15;
int locate_calls = 0;
XrPosef runtime_pose{{0.02f, -0.03f, 0, 0.9993497736f}, {0.001f, 0.002f, -0.003f}};
XrResult XRAPI_CALL CreateAction(XrActionSet, const XrActionCreateInfo*, XrAction* out) {
    if (XR_SUCCEEDED(mutation_result)) *out = next_action;
    return mutation_result;
}
XrResult XRAPI_CALL CreateSpace(XrSession, const XrActionSpaceCreateInfo*, XrSpace* out) {
    if (XR_SUCCEEDED(mutation_result)) *out = next_space;
    return mutation_result;
}
XrResult XRAPI_CALL Suggest(XrInstance, const XrInteractionProfileSuggestedBinding*) { return mutation_result; }
XrResult XRAPI_CALL DestroyAction(XrAction) { return mutation_result; }
XrResult XRAPI_CALL DestroySet(XrActionSet) { return mutation_result; }
XrResult XRAPI_CALL DestroySpace(XrSpace) { return mutation_result; }
XrResult XRAPI_CALL StringToPath(XrInstance, const char* text, XrPath* out) {
    *out = std::strcmp(text, "/interaction_profiles/ext/eye_gaze_interaction") == 0 ? eye_profile :
           std::strcmp(text, "/user/eyes_ext") == 0 ? eye_user : eye_pose;
    return XR_SUCCESS;
}
XrResult XRAPI_CALL Locate(XrSpace, XrSpace, XrTime time, XrSpaceLocation* out) {
    ++locate_calls;
    Expect(time == 123456, "requested gaze time must reach runtime unchanged");
    if (XR_SUCCEEDED(locate_result)) {
        out->pose = runtime_pose;
        out->locationFlags = flags;
        if (out->next) reinterpret_cast<XrEyeGazeSampleTimeEXT*>(out->next)->time = 123000;
    }
    return locate_result;
}
template<class T> T Dispatch(const char* name) {
    PFN_xrVoidFunction function = nullptr;
    Expect(xrGetInstanceProcAddr(instance, name, &function) == XR_SUCCESS && function,
           "gaze tracking dispatch must be available");
    return reinterpret_cast<T>(function);
}
XrAction MakeAction(uintptr_t handle, const char* name = "user_intent") {
    next_action = Handle<XrAction>(handle);
    XrActionCreateInfo info{XR_TYPE_ACTION_CREATE_INFO};
    info.actionType = XR_ACTION_TYPE_POSE_INPUT;
    std::strncpy(info.actionName, name, sizeof(info.actionName)-1);
    XrAction result = XR_NULL_HANDLE;
    Expect(Dispatch<PFN_xrCreateAction>("xrCreateAction")(action_set, &info, &result) == mutation_result,
           "create action result must be preserved");
    return result;
}
XrSpace MakeSpace(XrAction action, uintptr_t handle, XrPath subaction = XR_NULL_PATH) {
    next_space = Handle<XrSpace>(handle);
    XrActionSpaceCreateInfo info{XR_TYPE_ACTION_SPACE_CREATE_INFO};
    info.action = action;
    info.subactionPath = subaction;
    info.poseInActionSpace.orientation.w = 1;
    XrSpace result = XR_NULL_HANDLE;
    Expect(Dispatch<PFN_xrCreateActionSpace>("xrCreateActionSpace")(session, &info, &result) == mutation_result,
           "create space result must be preserved");
    return result;
}
void Bind(XrAction action, XrPath profile = eye_profile, XrPath path = eye_pose) {
    XrActionSuggestedBinding binding{action, path};
    XrInteractionProfileSuggestedBinding info{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
    info.interactionProfile = profile;
    info.countSuggestedBindings = 1;
    info.suggestedBindings = &binding;
    Expect(Dispatch<PFN_xrSuggestInteractionProfileBindings>("xrSuggestInteractionProfileBindings")(instance, &info)
           == mutation_result, "binding result must be preserved");
}
void CheckPassThrough(XrSpace space, XrSpace base) {
    XrEyeGazeSampleTimeEXT sample{XR_TYPE_EYE_GAZE_SAMPLE_TIME_EXT};
    XrSpaceLocation out{XR_TYPE_SPACE_LOCATION, &sample};
    const int before = locate_calls;
    Expect(Dispatch<PFN_xrLocateSpace>("xrLocateSpace")(space, base, 123456, &out) == locate_result,
           "runtime locate result changed");
    Expect(locate_calls == before + 1, "gaze bypass must not issue additional runtime queries");
    if (XR_SUCCEEDED(locate_result)) {
        Expect(std::memcmp(&out.pose, &runtime_pose, sizeof(runtime_pose)) == 0,
               "head-relative gaze must preserve runtime position and orientation exactly");
        Expect(out.locationFlags == flags && out.next == &sample && sample.time == 123000,
               "gaze bypass must preserve flags, next chain, and sample time");
    }
}
}

namespace depthxr {
class PivotGazeTestPeer {
public:
    static void Prepare() {
        auto& l = OpenXrLayer::Instance();
        l.ResetInstanceState();
        l.ResetSessionState();
        l.has_loaded_config_ = true;
        l.instance_ = instance;
        l.resolved_settings_generation_ = l.config_generation_;
        l.resolved_settings_session_ = l.active_session_;
        l.resolved_settings_ = {};
        l.resolved_settings_.core.enabled = true;
        l.resolved_settings_.pivotxr.enabled = true;
        l.resolved_settings_.pivotxr.profiles = {PivotXrResolvedProfile{}};
        l.pivotxr_activation_gain_ = 1;
        l.pivotxr_smoothed_extra_yaw_radians_ = 0.65;
        l.pivotxr_smoothed_extra_pitch_radians_ = 0.2;
        l.tracked_view_spaces_ = {view};
        l.tracked_local_spaces_ = {local};
        l.next_create_action_ = &::CreateAction;
        l.next_destroy_action_ = &::DestroyAction;
        l.next_destroy_action_set_ = &::DestroySet;
        l.next_create_action_space_ = &::CreateSpace;
        l.next_destroy_space_ = &::DestroySpace;
        l.next_suggest_interaction_profile_bindings_ = &::Suggest;
        l.next_string_to_path_ = &::StringToPath;
        l.next_locate_space_ = &::Locate;
    }
    static bool Exempt(XrSpace space, XrSpace base = view) {
        return OpenXrLayer::Instance().IsHeadRelativeEyeGaze(space, base);
    }
    static void ResetSession() { OpenXrLayer::Instance().ResetSessionState(); }
    static void RestoreView() { OpenXrLayer::Instance().tracked_view_spaces_ = {view}; }
    static void ResetInstance() { OpenXrLayer::Instance().ResetInstanceState(); }
    static void CheckOtherTransforms(XrSpace controller) {
        auto& l = OpenXrLayer::Instance();
        // Exercise the actual public locate path, including the inverse VIEW
        // query that previously caught eye gaze, with an ordinary controller.
        XrSpaceLocation out{XR_TYPE_SPACE_LOCATION};
        l.LocateSpace(controller, view, 123456, &out);
        Expect(std::memcmp(&out.pose, &runtime_pose, sizeof(runtime_pose)) != 0,
               "controller-relative VIEW transform must still apply Pivot");
        l.LocateSpace(view, local, 123456, &out);
        Expect(std::memcmp(&out.pose, &runtime_pose, sizeof(runtime_pose)) != 0,
               "world-relative head transform must still apply Pivot");
    }
    static void CheckLocateSpacesAndNativeCombinedEye() {
        auto& l = OpenXrLayer::Instance();
        Prepare();
        // 2.25: Native XR_REFERENCE_SPACE_TYPE_COMBINED_EYE_VARJO must be exempted under Pivot.
        const auto native_eye = Handle<XrSpace>(77);
        l.varjo_compatible_quadviews_active_ = true;
        l.next_create_reference_space_ = [](XrSession, const XrReferenceSpaceCreateInfo*, XrSpace* out) -> XrResult {
            *out = Handle<XrSpace>(77);
            return XR_SUCCESS;
        };
        XrReferenceSpaceCreateInfo ref_info{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
        ref_info.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_COMBINED_EYE_VARJO;
        ref_info.poseInReferenceSpace.orientation.w = 1.0f;
        XrSpace created_eye = XR_NULL_HANDLE;
        Expect(l.CreateReferenceSpace(session, &ref_info, &created_eye) == XR_SUCCESS && created_eye == native_eye,
               "create native COMBINED_EYE_VARJO");
        Expect(l.IsHeadRelativeEyeGaze(native_eye, view) && l.IsHeadRelativeEyeGaze(view, native_eye),
               "2.25: native COMBINED_EYE_VARJO must be exempted in IsHeadRelativeEyeGaze");
        CheckPassThrough(native_eye, view);
        CheckPassThrough(view, native_eye);

        // 1.12: xrLocateSpaces and xrLocateSpacesKHR apply Pivot read-only cache,
        // preserve locationFlags (position untouched when POSITION_VALID unset),
        // rotate XrSpaceVelocities, and exempt native COMBINED_EYE_VARJO.
        static int locate_spaces_calls = 0;
        static XrTime last_spaces_time = 0;
        auto mock_locate_spaces = [](XrSession, const XrSpacesLocateInfo* info, XrSpaceLocations* out) -> XrResult {
            ++locate_spaces_calls;
            last_spaces_time = info->time;
            auto* vels = reinterpret_cast<XrSpaceVelocities*>(out->next);
            for (uint32_t i = 0; i < info->spaceCount && i < out->locationCount; ++i) {
                out->locations[i].pose = runtime_pose;
                // Space 0 (local): orientation+position valid; space 1 (unpositioned): orientation only;
                // space 2 (native_eye): orientation+position valid.
                out->locations[i].locationFlags =
                    i == 1 ? XR_SPACE_LOCATION_ORIENTATION_VALID_BIT
                           : (XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT |
                              XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT);
                if (vels && vels->type == XR_TYPE_SPACE_VELOCITIES && i < vels->velocityCount) {
                    vels->velocities[i].velocityFlags =
                        XR_SPACE_VELOCITY_LINEAR_VALID_BIT | XR_SPACE_VELOCITY_ANGULAR_VALID_BIT;
                    vels->velocities[i].linearVelocity = {1.0f, 0.0f, 0.0f};
                    vels->velocities[i].angularVelocity = {0.0f, 1.0f, 0.0f};
                }
            }
            return XR_SUCCESS;
        };
        l.next_locate_spaces_ = mock_locate_spaces;
        l.next_locate_spaces_khr_ = mock_locate_spaces;
        // Verify xrGetInstanceProcAddr exposes both core and KHR hooks when runtime supports them.
        Expect(Dispatch<PFN_xrLocateSpaces>("xrLocateSpaces") != nullptr &&
                   Dispatch<PFN_xrLocateSpacesKHR>("xrLocateSpacesKHR") != nullptr,
               "1.12: xrLocateSpaces and xrLocateSpacesKHR must be hooked when runtime provides them");

        // Seed Pivot's read-only canonical VIEW-space delta cache for display time 123456.
        const float half_yaw = 0.5f; // ~57 deg yaw
        OpenXrLayer::PivotPoseDeltaFrame cached{};
        cached.canonical_view_pose_delta.orientation = {0.0f, std::sin(half_yaw), 0.0f, std::cos(half_yaw)};
        cached.canonical_view_pose_delta.position = {0.25f, 0.0f, 0.0f};
        l.cached_pivot_pose_deltas_[123456] = cached;
        const auto before_smoothing = l.pivotxr_last_smoothing_wall_time_;

        const XrSpace spaces[3] = {local, Handle<XrSpace>(88), native_eye};
        XrSpacesLocateInfo batch_info{XR_TYPE_SPACES_LOCATE_INFO};
        batch_info.baseSpace = view;
        batch_info.time = 123456;
        batch_info.spaceCount = 3;
        batch_info.spaces = spaces;

        XrSpaceLocationData loc_data[3]{};
        XrSpaceVelocityData vel_data[3]{};
        XrSpaceVelocities velocities{XR_TYPE_SPACE_VELOCITIES};
        velocities.velocityCount = 3;
        velocities.velocities = vel_data;
        XrSpaceLocations locations{XR_TYPE_SPACE_LOCATIONS, &velocities};
        locations.locationCount = 3;
        locations.locations = loc_data;

        Expect(Dispatch<PFN_xrLocateSpaces>("xrLocateSpaces")(session, &batch_info, &locations) == XR_SUCCESS,
               "1.12: xrLocateSpaces must succeed");
        Expect(l.pivotxr_last_smoothing_wall_time_ == before_smoothing,
               "1.12: xrLocateSpaces must never advance Pivot smoothing drive");
        Expect(std::memcmp(&loc_data[0].pose, &runtime_pose, sizeof(runtime_pose)) != 0,
               "1.12: xrLocateSpaces must apply Pivot delta to world space in VIEW");
        Expect(loc_data[0].locationFlags ==
                   (XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT |
                    XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT),
               "1.12: xrLocateSpaces must preserve locationFlags including TRACKED_BIT");
        Expect(std::memcmp(&loc_data[1].pose.orientation, &runtime_pose.orientation, sizeof(runtime_pose.orientation)) != 0 &&
                   std::memcmp(&loc_data[1].pose.position, &runtime_pose.position, sizeof(runtime_pose.position)) == 0,
               "1.12: xrLocateSpaces must not modify position when POSITION_VALID_BIT is unset");
        Expect(std::memcmp(&loc_data[2].pose, &runtime_pose, sizeof(runtime_pose)) == 0,
               "1.12+2.25: xrLocateSpaces must leave native COMBINED_EYE_VARJO untouched");
        Expect(std::abs(vel_data[0].linearVelocity.x - 1.0f) > 0.1f &&
                   std::abs(vel_data[2].linearVelocity.x - 1.0f) < 1e-6f,
               "1.12: xrLocateSpaces must rotate velocities for pivoted entries and preserve gaze velocity");

        // Also test xrLocateSpacesKHR dispatch.
        const int before_khr = locate_spaces_calls;
        Expect(Dispatch<PFN_xrLocateSpacesKHR>("xrLocateSpacesKHR")(session, &batch_info, &locations) == XR_SUCCESS &&
                   locate_spaces_calls == before_khr + 1,
               "1.12: xrLocateSpacesKHR must route through LocateSpaces");
    }

    // E1-1: xrDestroySpace(anchor_space) racing with unlocked internal
    // xrLocateSpace(anchor_space, ...) across LocateViews, scalar LocateSpace,
    // and batched LocateSpaces must wait for the in-flight locate to exit
    // before invoking next_destroy_space_.
    static void CheckAnchorDestroyPinnedAcrossLocateSites() {
        auto& l = OpenXrLayer::Instance();
        struct PinRaceState {
            std::mutex m;
            std::condition_variable cv;
            XrSpace anchor{Handle<XrSpace>(901)};
            bool locate_entered{false};
            bool allow_locate_exit{false};
            bool locate_exited{false};
            bool destroy_entered_while_in_flight{false};
            bool destroy_called{false};
        };
        static PinRaceState* g_race = nullptr;

        for (int site = 0; site < 3; ++site) {
            Prepare();
            PinRaceState race;
            g_race = &race;
            const XrSpace anchor_space = race.anchor;
            const XrSpace alt_ref = Handle<XrSpace>(902);
            l.tracked_local_spaces_.insert(anchor_space);
            l.tracked_stage_spaces_.insert(alt_ref);
            l.internal_view_space_ = view;
            l.pivotxr_translation_anchor_ = OpenXrLayer::PivotTranslationAnchor{{0.0f, 1.5f, 0.0f}, anchor_space};
            l.next_locate_space_ = [](XrSpace space, XrSpace, XrTime, XrSpaceLocation* out) -> XrResult {
                out->locationFlags =
                    XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT;
                out->pose = {{0, 0, 0, 1}, {0, 0, 0}};
                if (g_race && space == g_race->anchor) {
                    std::unique_lock<std::mutex> lk(g_race->m);
                    g_race->locate_entered = true;
                    g_race->cv.notify_all();
                    g_race->cv.wait_for(lk, std::chrono::seconds(2), [] { return g_race->allow_locate_exit; });
                    g_race->locate_exited = true;
                }
                return XR_SUCCESS;
            };
            l.next_locate_views_ = [](XrSession, const XrViewLocateInfo*, XrViewState* state, uint32_t cap,
                                      uint32_t* out_count, XrView* views) -> XrResult {
                state->viewStateFlags =
                    XR_VIEW_STATE_ORIENTATION_VALID_BIT | XR_VIEW_STATE_POSITION_VALID_BIT;
                *out_count = std::min<uint32_t>(cap, 2);
                for (uint32_t i = 0; i < *out_count; ++i) {
                    views[i].pose = {{0, 0, 0, 1}, {i == 0 ? -0.03f : 0.03f, 0, 0}};
                    views[i].fov = {-0.8f, 0.8f, 0.8f, -0.8f};
                }
                return XR_SUCCESS;
            };
            l.next_locate_spaces_ = [](XrSession, const XrSpacesLocateInfo* info,
                                       XrSpaceLocations* out) -> XrResult {
                for (uint32_t i = 0; i < info->spaceCount && i < out->locationCount; ++i) {
                    out->locations[i].locationFlags =
                        XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT;
                    out->locations[i].pose = {{0, 0, 0, 1}, {0, 0, 0}};
                }
                return XR_SUCCESS;
            };
            l.next_destroy_space_ = [](XrSpace space) -> XrResult {
                if (g_race && space == g_race->anchor) {
                    std::scoped_lock lk(g_race->m);
                    if (g_race->locate_entered && !g_race->locate_exited) {
                        g_race->destroy_entered_while_in_flight = true;
                    }
                    g_race->destroy_called = true;
                    g_race->cv.notify_all();
                }
                return XR_SUCCESS;
            };

            std::thread loc_thread([&] {
                if (site == 0) {
                    XrViewLocateInfo info{XR_TYPE_VIEW_LOCATE_INFO};
                    info.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
                    info.displayTime = 200000;
                    info.space = alt_ref;
                    XrViewState st{XR_TYPE_VIEW_STATE};
                    XrView views[2]{{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
                    uint32_t count = 0;
                    l.LocateViews(session, &info, &st, 2, &count, views);
                } else if (site == 1) {
                    XrSpaceLocation loc{XR_TYPE_SPACE_LOCATION};
                    l.LocateSpace(view, alt_ref, 200001, &loc);
                } else {
                    const XrSpace spaces[1] = {view};
                    XrSpacesLocateInfo info{XR_TYPE_SPACES_LOCATE_INFO};
                    info.baseSpace = alt_ref;
                    info.time = 200002;
                    info.spaceCount = 1;
                    info.spaces = spaces;
                    XrSpaceLocationData data[1]{};
                    XrSpaceLocations locs{XR_TYPE_SPACE_LOCATIONS};
                    locs.locationCount = 1;
                    locs.locations = data;
                    l.LocateSpaces(session, &info, &locs, false);
                }
            });

            {
                std::unique_lock<std::mutex> lk(race.m);
                Expect(race.cv.wait_for(lk, std::chrono::seconds(2), [&] { return race.locate_entered; }),
                       "E1-1: internal anchor locate never entered");
            }
            std::thread destroy_thread([&] { l.DestroySpace(anchor_space); });
            std::this_thread::sleep_for(std::chrono::milliseconds(40));
            {
                std::scoped_lock lk(race.m);
                Expect(!race.destroy_called && !race.destroy_entered_while_in_flight,
                       "E1-1: xrDestroySpace must wait while internal anchor locate is in flight");
                race.allow_locate_exit = true;
                race.cv.notify_all();
            }
            loc_thread.join();
            destroy_thread.join();
            Expect(race.destroy_called && !race.destroy_entered_while_in_flight,
                   "E1-1: xrDestroySpace must complete cleanly once internal anchor locate exits");
            g_race = nullptr;
        }
        Prepare();
    }

    // E1-6: Offset VIEW spaces (both translated and rotated+translated) must
    // produce identical rigid-body poses between scalar xrLocateSpace, batched
    // xrLocateSpaces, and the analytic formula P'_{L<-S} = P_{L<-V} * Delta_V * O,
    // for both VIEW-in-LOCAL and LOCAL-in-VIEW queries.
    static void CheckOffsetViewSpaceConjugation() {
        auto& l = OpenXrLayer::Instance();
        Prepare();
        l.next_create_reference_space_ = [](XrSession, const XrReferenceSpaceCreateInfo*, XrSpace* out) -> XrResult {
            *out = next_space;
            return XR_SUCCESS;
        };

        auto same_pose = [](const XrPosef& a, const XrPosef& b) {
            const float dot = a.orientation.x * b.orientation.x + a.orientation.y * b.orientation.y +
                              a.orientation.z * b.orientation.z + a.orientation.w * b.orientation.w;
            const float pos_err = std::hypot(a.position.x - b.position.x, a.position.y - b.position.y,
                                             a.position.z - b.position.z);
            return std::abs(dot) > 0.99999f && pos_err < 1e-4f;
        };

        // Test 1: translated VIEW offset (0, 0, -1), Test 2: rotated + translated offset.
        const XrPosef offsets[2] = {
            {{0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, -1.0f}},
            {{0.0f, std::sin(0.25f), 0.0f, std::cos(0.25f)}, {0.2f, -0.1f, -1.0f}},
        };

        // Canonical VIEW delta: 30 deg yaw about head + small translation.
        const float half_yaw = 0.26179939f; // 15 deg -> 30 deg yaw
        OpenXrLayer::PivotPoseDeltaFrame cached{};
        cached.canonical_view_pose_delta.orientation = {0.0f, std::sin(half_yaw), 0.0f, std::cos(half_yaw)};
        cached.canonical_view_pose_delta.position = {0.1f, 0.0f, -0.05f};
        l.cached_pivot_pose_deltas_[555000] = cached;

        static XrPosef g_mock_pose{};
        l.next_locate_space_ = [](XrSpace, XrSpace, XrTime, XrSpaceLocation* out) -> XrResult {
            out->locationFlags = XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT;
            out->pose = g_mock_pose;
            if (auto* vel = reinterpret_cast<XrSpaceVelocity*>(out->next);
                vel && vel->type == XR_TYPE_SPACE_VELOCITY) {
                vel->velocityFlags = XR_SPACE_VELOCITY_LINEAR_VALID_BIT | XR_SPACE_VELOCITY_ANGULAR_VALID_BIT;
                vel->linearVelocity = {-0.45f, 0.0f, 0.26f};
                vel->angularVelocity = {0.0f, 0.52f, 0.0f};
            }
            return XR_SUCCESS;
        };
        l.next_locate_spaces_ = [](XrSession, const XrSpacesLocateInfo* info, XrSpaceLocations* out) -> XrResult {
            auto* vels = reinterpret_cast<XrSpaceVelocities*>(out->next);
            for (uint32_t i = 0; i < info->spaceCount && i < out->locationCount; ++i) {
                out->locations[i].locationFlags =
                    XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT;
                out->locations[i].pose = g_mock_pose;
                if (vels && vels->type == XR_TYPE_SPACE_VELOCITIES && i < vels->velocityCount) {
                    vels->velocities[i].velocityFlags =
                        XR_SPACE_VELOCITY_LINEAR_VALID_BIT | XR_SPACE_VELOCITY_ANGULAR_VALID_BIT;
                    vels->velocities[i].linearVelocity = {-0.45f, 0.0f, 0.26f};
                    vels->velocities[i].angularVelocity = {0.0f, 0.52f, 0.0f};
                }
            }
            return XR_SUCCESS;
        };

        for (int idx = 0; idx < 2; ++idx) {
            next_space = Handle<XrSpace>(950 + idx);
            XrReferenceSpaceCreateInfo ci{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
            ci.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
            ci.poseInReferenceSpace = offsets[idx];
            XrSpace hud_view = XR_NULL_HANDLE;
            Expect(l.CreateReferenceSpace(session, &ci, &hud_view) == XR_SUCCESS, "E1-6: create offset VIEW space");

            // Head at origin looking forward: P_{L<-S} = O.
            // Expected rigid pivoted pose: P'_{L<-S} = Delta_V * O.
            g_mock_pose = offsets[idx];
            const XrQuaternionf& dq = cached.canonical_view_pose_delta.orientation;
            const auto rot_vec = [&](const XrVector3f& v) -> XrVector3f {
                const float tx = 2.0f * (dq.y * v.z - dq.z * v.y);
                const float ty = 2.0f * (dq.z * v.x - dq.x * v.z);
                const float tz = 2.0f * (dq.x * v.y - dq.y * v.x);
                return {v.x + dq.w * tx + (dq.y * tz - dq.z * ty), v.y + dq.w * ty + (dq.z * tx - dq.x * tz),
                        v.z + dq.w * tz + (dq.x * ty - dq.y * tx)};
            };
            const XrVector3f ro = rot_vec(offsets[idx].position);
            const XrQuaternionf& oq = offsets[idx].orientation;
            const XrPosef expected_hud_in_local{
                {dq.w * oq.x + dq.x * oq.w + dq.y * oq.z - dq.z * oq.y,
                 dq.w * oq.y - dq.x * oq.z + dq.y * oq.w + dq.z * oq.x,
                 dq.w * oq.z + dq.x * oq.y - dq.y * oq.x + dq.z * oq.w,
                 dq.w * oq.w - dq.x * oq.x - dq.y * oq.y - dq.z * oq.z},
                {ro.x + cached.canonical_view_pose_delta.position.x,
                 ro.y + cached.canonical_view_pose_delta.position.y,
                 ro.z + cached.canonical_view_pose_delta.position.z},
            };

            XrSpaceVelocity scalar_vel{XR_TYPE_SPACE_VELOCITY};
            XrSpaceLocation scalar_loc{XR_TYPE_SPACE_LOCATION, &scalar_vel};
            Expect(l.LocateSpace(hud_view, local, 555000, &scalar_loc) == XR_SUCCESS, "E1-6: scalar LocateSpace");

            XrSpacesLocateInfo batch_info{XR_TYPE_SPACES_LOCATE_INFO};
            batch_info.baseSpace = local;
            batch_info.time = 555000;
            batch_info.spaceCount = 1;
            batch_info.spaces = &hud_view;
            XrSpaceLocationData batch_data{};
            XrSpaceVelocityData batch_vel_data{};
            XrSpaceVelocities batch_vels{XR_TYPE_SPACE_VELOCITIES};
            batch_vels.velocityCount = 1;
            batch_vels.velocities = &batch_vel_data;
            XrSpaceLocations batch_locs{XR_TYPE_SPACE_LOCATIONS, &batch_vels};
            batch_locs.locationCount = 1;
            batch_locs.locations = &batch_data;
            Expect(l.LocateSpaces(session, &batch_info, &batch_locs, false) == XR_SUCCESS,
                   "E1-6: batched LocateSpaces");

            Expect(same_pose(scalar_loc.pose, expected_hud_in_local),
                   "E1-6: scalar LocateSpace must match analytic rigid-body offset VIEW pose");
            Expect(same_pose(batch_data.pose, expected_hud_in_local),
                   "E1-6: batched LocateSpaces must conjugate canonical delta by VIEW offset");
            Expect(same_pose(scalar_loc.pose, batch_data.pose),
                   "E1-6: scalar LocateSpace and batched LocateSpaces must match on offset VIEW space");
            const float lin_vel_err = std::hypot(scalar_vel.linearVelocity.x - batch_vel_data.linearVelocity.x,
                                                 scalar_vel.linearVelocity.y - batch_vel_data.linearVelocity.y,
                                                 scalar_vel.linearVelocity.z - batch_vel_data.linearVelocity.z);
            const float ang_vel_err = std::hypot(scalar_vel.angularVelocity.x - batch_vel_data.angularVelocity.x,
                                                 scalar_vel.angularVelocity.y - batch_vel_data.angularVelocity.y,
                                                 scalar_vel.angularVelocity.z - batch_vel_data.angularVelocity.z);
            Expect(lin_vel_err < 1e-4f && ang_vel_err < 1e-4f,
                   "E1-6: scalar XrSpaceVelocity and batched XrSpaceVelocities must rotate identically");

            // Also verify LOCAL in hud_view (base_is_view): scalar and batched must match.
            const XrQuaternionf inv_oq{-oq.x, -oq.y, -oq.z, oq.w};
            const auto rot_inv_o = [&](const XrVector3f& v) -> XrVector3f {
                const float tx = 2.0f * (inv_oq.y * v.z - inv_oq.z * v.y);
                const float ty = 2.0f * (inv_oq.z * v.x - inv_oq.x * v.z);
                const float tz = 2.0f * (inv_oq.x * v.y - inv_oq.y * v.x);
                return {v.x + inv_oq.w * tx + (inv_oq.y * tz - inv_oq.z * ty),
                        v.y + inv_oq.w * ty + (inv_oq.z * tx - inv_oq.x * tz),
                        v.z + inv_oq.w * tz + (inv_oq.x * ty - inv_oq.y * tx)};
            };
            g_mock_pose = {inv_oq,
                           rot_inv_o({-offsets[idx].position.x, -offsets[idx].position.y, -offsets[idx].position.z})};
            XrSpaceLocation scalar_inv{XR_TYPE_SPACE_LOCATION};
            Expect(l.LocateSpace(local, hud_view, 555000, &scalar_inv) == XR_SUCCESS, "E1-6: scalar inverted");
            batch_info.baseSpace = hud_view;
            batch_info.spaces = &local;
            Expect(l.LocateSpaces(session, &batch_info, &batch_locs, false) == XR_SUCCESS, "E1-6: batched inverted");
            Expect(same_pose(scalar_inv.pose, batch_data.pose),
                   "E1-6: scalar and batched LOCAL-in-offset-VIEW must match");
        }
        Prepare();
    }

    // Audit F2: live native Quadviews tracking switch (Eye -> Fixed) racing with
    // an active LocateVarjoRenderingGaze call must NOT destroy either private
    // space while xrLocateSpace is in flight, must destroy both cleanly once the
    // locate exits, and must clamp LocateVarjoRenderingGaze's time under
    // Sequenced Turbo (ClampTurboLocateTime).
    static void CheckNativeVarjoGazePinnedAcrossLiveTrackingSwitch() {
        auto& l = OpenXrLayer::Instance();
        Prepare();

        struct VarjoRaceState {
            std::mutex m;
            std::condition_variable cv;
            XrSpace combined_eye{Handle<XrSpace>(951)};
            XrSpace native_view{Handle<XrSpace>(952)};
            bool locate_entered{false};
            bool allow_locate_exit{false};
            bool locate_exited{false};
            bool destroy_while_in_flight{false};
            int combined_eye_destroyed{0};
            int native_view_destroyed{0};
            XrTime last_locate_time{0};
        };
        static VarjoRaceState* g_varjo_race = nullptr;

        VarjoRaceState race;
        g_varjo_race = &race;

        {
            std::scoped_lock lk(l.mutex_);
            l.active_session_ = session;
            l.varjo_compatible_quadviews_active_ = true;
            l.varjo_foveated_rendering_extension_requested_ = true;
            l.has_loaded_config_ = true;
            l.config_.core.enabled = true;
            l.config_.quadviews.enabled = true;
            l.config_.quadviews.defaults.tracking_mode = QuadViewsTrackingMode::Eye;
            l.resolved_settings_.core.enabled = true;
            l.resolved_settings_.quadviews.enabled = true;
            l.resolved_settings_.quadviews.tracking_mode = QuadViewsTrackingMode::Eye;
            l.varjo_native_combined_eye_space_ = race.combined_eye;
            l.varjo_native_view_space_ = race.native_view;
            l.varjo_native_foveation_resources_attempted_ = true;
        }
        {
            std::scoped_lock tlk(l.turbo_mutex_);
            l.turbo_seq_state_ = OpenXrLayer::TurboSequencedState::kActive;
            l.turbo_last_predicted_display_time_ = 500000;
        }

        l.next_locate_space_ = [](XrSpace space, XrSpace base, XrTime time, XrSpaceLocation* out) -> XrResult {
            out->locationFlags = XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT;
            out->pose = {{0, 0, 0, 1}, {0, 0, 0}};
            if (g_varjo_race && space == g_varjo_race->combined_eye && base == g_varjo_race->native_view) {
                std::unique_lock<std::mutex> lk(g_varjo_race->m);
                g_varjo_race->last_locate_time = time;
                g_varjo_race->locate_entered = true;
                g_varjo_race->cv.notify_all();
                g_varjo_race->cv.wait_for(lk, std::chrono::seconds(2), [] { return g_varjo_race->allow_locate_exit; });
                g_varjo_race->locate_exited = true;
            }
            return XR_SUCCESS;
        };
        l.next_destroy_space_ = [](XrSpace space) -> XrResult {
            if (g_varjo_race && (space == g_varjo_race->combined_eye || space == g_varjo_race->native_view)) {
                std::scoped_lock lk(g_varjo_race->m);
                if (g_varjo_race->locate_entered && !g_varjo_race->locate_exited) {
                    g_varjo_race->destroy_while_in_flight = true;
                }
                if (space == g_varjo_race->combined_eye) ++g_varjo_race->combined_eye_destroyed;
                if (space == g_varjo_race->native_view) ++g_varjo_race->native_view_destroyed;
                g_varjo_race->cv.notify_all();
            }
            return XR_SUCCESS;
        };

        XrResult gaze_res = XR_SUCCESS;
        XrSpaceLocationFlags gaze_flags = 0;
        bool tracked_out = true;
        std::thread gaze_thread([&] {
            // Pass a future fabricated app display time (900000 > 500000) to also verify clamping.
            tracked_out = l.LocateVarjoRenderingGaze(900000, &gaze_res, &gaze_flags);
        });

        {
            std::unique_lock<std::mutex> lk(race.m);
            Expect(race.cv.wait_for(lk, std::chrono::seconds(2), [&] { return race.locate_entered; }),
                   "F2: LocateVarjoRenderingGaze never reached downstream xrLocateSpace");
            Expect(race.last_locate_time == 500000,
                   "F2: LocateVarjoRenderingGaze must clamp displayTime under active Sequenced Turbo");
        }

        // Concurrently switch tracking mode from Eye -> Head (Fixed) and refresh settings (invoking
        // DestroyVarjoNativeFoveationResources while LocateVarjoRenderingGaze is still in flight).
        {
            std::scoped_lock lk(l.mutex_);
            l.config_.quadviews.defaults.tracking_mode = QuadViewsTrackingMode::Head;
            l.RefreshResolvedSettings();
        }

        {
            std::scoped_lock lk(race.m);
            Expect(!race.destroy_while_in_flight &&
                       race.combined_eye_destroyed == 0 && race.native_view_destroyed == 0,
                   "F2: DestroyVarjoNativeFoveationResources must defer destroying pinned spaces while locate is in flight");
            race.allow_locate_exit = true;
            race.cv.notify_all();
        }

        gaze_thread.join();

        {
            std::scoped_lock lk(race.m);
            Expect(!race.destroy_while_in_flight, "F2: spaces must never be destroyed while locate is in flight");
            Expect(race.combined_eye_destroyed == 1 && race.native_view_destroyed == 1,
                   "F2: both retired native Varjo spaces must be destroyed cleanly once locate unpins them");
        }
        Expect(!tracked_out, "F2: locate retired by live Eye->Fixed transition must return false (fixed fallback)");
        g_varjo_race = nullptr;
        {
            std::scoped_lock tlk(l.turbo_mutex_);
            l.turbo_seq_state_ = OpenXrLayer::TurboSequencedState::kInactive;
            l.turbo_last_predicted_display_time_ = 0;
        }
        Prepare();
    }

    // P4: Mid-frame live config disable (Pivot-only, Depth-only, suite
    // core.enabled, and overlapping pipelined frames) must preserve the
    // per-frame correction data associated with the geometry already returned
    // to the application while keeping newly disabled frames untouched.
    static void CheckMidFrameConfigDisablePreservesCorrection() {
        auto& l = OpenXrLayer::Instance();
        auto yaw_deg = [](const XrQuaternionf& q) {
            const double siny = 2.0 * (static_cast<double>(q.w) * q.y + static_cast<double>(q.z) * q.x);
            const double cosy = 1.0 - 2.0 * (static_cast<double>(q.y) * q.y + static_cast<double>(q.x) * q.x);
            return std::atan2(siny, cosy) * (180.0 / 3.14159265358979323846);
        };

        for (const int mode : {0, 1, 2, 3}) {
            // 0 = Pivot-only disable, 1 = Suite (core.enabled) disable,
            // 2 = Overlapping pipelined frames (N pivoted, disable, locate N+1, EndFrame N, EndFrame N+1),
            // 3 = Depth Anchor-only disable
            Prepare();
            l.active_session_ = session;
            l.resolved_settings_session_ = session;
            l.resolved_settings_generation_ = l.config_generation_;
            l.active_primary_view_configuration_type_ = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
            l.active_runtime_view_configuration_type_ = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
            l.has_active_primary_view_configuration_ = true;
            l.internal_view_space_ = view;
            l.tracked_view_spaces_.insert(view);
            l.tracked_local_spaces_.insert(local);

            static double s_submitted_yaw_deg = 0.0;
            static float s_submitted_left_x = 0.0f;
            static int s_end_calls = 0;
            s_submitted_yaw_deg = 0.0;
            s_submitted_left_x = 0.0f;
            s_end_calls = 0;

            l.next_locate_space_ = [](XrSpace, XrSpace, XrTime, XrSpaceLocation* out) -> XrResult {
                out->locationFlags =
                    XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT |
                    XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT | XR_SPACE_LOCATION_POSITION_TRACKED_BIT;
                out->pose = {{0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 1.5f, 0.0f}};
                return XR_SUCCESS;
            };
            l.next_locate_views_ = [](XrSession, const XrViewLocateInfo*, XrViewState* st, uint32_t cap,
                                      uint32_t* cnt, XrView* views) -> XrResult {
                st->viewStateFlags =
                    XR_VIEW_STATE_ORIENTATION_VALID_BIT | XR_VIEW_STATE_POSITION_VALID_BIT |
                    XR_VIEW_STATE_ORIENTATION_TRACKED_BIT | XR_VIEW_STATE_POSITION_TRACKED_BIT;
                *cnt = std::min<uint32_t>(cap, 2);
                for (uint32_t i = 0; i < *cnt; ++i) {
                    views[i].pose = {{0.0f, 0.0f, 0.0f, 1.0f}, {i == 0 ? -0.032f : 0.032f, 1.5f, 0.0f}};
                    views[i].fov = {-0.8f, 0.8f, 0.8f, -0.8f};
                }
                return XR_SUCCESS;
            };
            l.next_end_frame_ = [](XrSession, const XrFrameEndInfo* info) -> XrResult {
                ++s_end_calls;
                if (info && info->layerCount > 0 && info->layers[0] &&
                    info->layers[0]->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION) {
                    const auto* proj = reinterpret_cast<const XrCompositionLayerProjection*>(info->layers[0]);
                    if (proj->viewCount >= 2 && proj->views) {
                        const auto& q = proj->views[0].pose.orientation;
                        const double siny = 2.0 * (static_cast<double>(q.w) * q.y + static_cast<double>(q.z) * q.x);
                        const double cosy = 1.0 - 2.0 * (static_cast<double>(q.y) * q.y + static_cast<double>(q.x) * q.x);
                        s_submitted_yaw_deg = std::atan2(siny, cosy) * (180.0 / 3.14159265358979323846);
                        s_submitted_left_x = proj->views[0].pose.position.x;
                    }
                }
                return XR_SUCCESS;
            };

            const XrTime t1 = 1'000'000'000LL;
            const XrTime t2 = 1'002'000'000LL; // intentionally within 5ms match window for overlapping-frame test!
            XrView views1[2]{{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
            XrView views2[2]{{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
            XrViewState vst{XR_TYPE_VIEW_STATE};
            uint32_t vcnt = 0;

            if (mode == 3) {
                // Depth Anchor-only: locate with boosted eye separation, then disable Depth before EndFrame.
                l.resolved_settings_.pivotxr.enabled = false;
                l.resolved_settings_.depthxr.enabled = true;
                l.resolved_settings_.depthxr.depth_anchor = true;
                l.resolved_settings_.depthxr.stereo_boost = 1.5;
                l.depthxr_toggle_enabled_ = true;
                l.depth_anchor_active_ = true;
            } else {
                // Pivot active with an explicit non-identity cached yaw (~10 deg).
                l.resolved_settings_.pivotxr.enabled = true;
                l.resolved_settings_.depthxr.enabled = false;
                l.pivotxr_engaged_ = true;
                l.pivotxr_activation_gain_ = 1.0;
                const float half_rad = 10.0f * 3.14159265358979323846f / 360.0f;
                const XrPosef delta{{0.0f, std::sin(half_rad), 0.0f, std::cos(half_rad)}, {0.0f, 0.0f, 0.0f}};
                l.CachePivotPoseDelta(t1, local, delta, {{0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 1.5f, 0.0f}});
            }

            XrViewLocateInfo li1{XR_TYPE_VIEW_LOCATE_INFO};
            li1.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
            li1.displayTime = t1;
            li1.space = local;
            Expect(l.LocateViews(session, &li1, &vst, 2, &vcnt, views1) == XR_SUCCESS, "P4: LocateViews(t1) failed");
            if (mode != 3) {
                // App received a pivoted pose (~10 deg yaw).
                Expect(std::abs(yaw_deg(views1[0].pose.orientation) - 10.0) < 0.5,
                       "P4: LocateViews(t1) did not return pivoted pose");
            } else {
                // App received boosted stereo separation (-0.048 m vs native -0.032 m).
                Expect(views1[0].pose.position.x < -0.040f,
                       "P4: LocateViews(t1) did not apply Depth stereo boost");
            }

            // Live mid-frame config disable BEFORE EndFrame(t1)!
            if (mode == 0 || mode == 2) {
                l.resolved_settings_.pivotxr.enabled = false;
            } else if (mode == 1) {
                l.resolved_settings_.core.enabled = false;
            } else {
                l.resolved_settings_.depthxr.enabled = false;
                l.resolved_settings_.depthxr.depth_anchor = false;
                l.depth_anchor_active_ = false;
            }

            if (mode == 2) {
                // Overlapping pipelined frame N+1 located AFTER disable (within 5ms!).
                XrViewLocateInfo li2 = li1;
                li2.displayTime = t2;
                Expect(l.LocateViews(session, &li2, &vst, 2, &vcnt, views2) == XR_SUCCESS, "P4: LocateViews(t2) failed");
                Expect(std::abs(yaw_deg(views2[0].pose.orientation)) < 0.1,
                       "P4: newly disabled frame N+1 must not receive Pivot rotation");
            }

            // Submit frame 1 with the exact poses returned to the app.
            XrCompositionLayerProjectionView pvs1[2]{{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW},
                                                     {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}};
            for (int i = 0; i < 2; ++i) {
                pvs1[i].pose = views1[i].pose;
                pvs1[i].fov = views1[i].fov;
                pvs1[i].subImage.swapchain = Handle<XrSwapchain>(500 + i);
                pvs1[i].subImage.imageRect = {{0, 0}, {64, 64}};
            }
            XrCompositionLayerProjection proj1{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
            proj1.space = local;
            proj1.viewCount = 2;
            proj1.views = pvs1;
            const XrCompositionLayerBaseHeader* layer_ptrs1[1] = {
                reinterpret_cast<const XrCompositionLayerBaseHeader*>(&proj1)};
            XrFrameEndInfo ei1{XR_TYPE_FRAME_END_INFO};
            ei1.displayTime = t1;
            ei1.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
            ei1.layerCount = 1;
            ei1.layers = layer_ptrs1;
            Expect(l.EndFrame(session, &ei1) == XR_SUCCESS && s_end_calls == 1, "P4: EndFrame(t1) failed");

            if (mode == 3) {
                // Depth Anchor must restore the native eye position (-0.032 m) on EndFrame(t1)!
                Expect(std::abs(s_submitted_left_x - (-0.032f)) < 0.002f,
                       "P4: EndFrame(t1) lost Depth Anchor restoration after mid-frame Depth disable");
            } else {
                // Pivot reverse delta must restore real head yaw (0 deg) on EndFrame(t1)!
                Expect(std::abs(s_submitted_yaw_deg) < 0.5,
                       "P4: EndFrame(t1) submitted un-reversed Pivot yaw after mid-frame disable");
            }

            if (mode == 2) {
                // Frame N+1 (located AFTER disable) must submit unmodified (0 deg yaw, no stale delta)!
                XrCompositionLayerProjectionView pvs2[2]{{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW},
                                                         {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}};
                for (int i = 0; i < 2; ++i) {
                    pvs2[i].pose = views2[i].pose;
                    pvs2[i].fov = views2[i].fov;
                    pvs2[i].subImage.swapchain = Handle<XrSwapchain>(500 + i);
                    pvs2[i].subImage.imageRect = {{0, 0}, {64, 64}};
                }
                XrCompositionLayerProjection proj2{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
                proj2.space = local;
                proj2.viewCount = 2;
                proj2.views = pvs2;
                const XrCompositionLayerBaseHeader* layer_ptrs2[1] = {
                    reinterpret_cast<const XrCompositionLayerBaseHeader*>(&proj2)};
                XrFrameEndInfo ei2{XR_TYPE_FRAME_END_INFO};
                ei2.displayTime = t2;
                ei2.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
                ei2.layerCount = 1;
                ei2.layers = layer_ptrs2;
                Expect(l.EndFrame(session, &ei2) == XR_SUCCESS && s_end_calls == 2, "P4: EndFrame(t2) failed");
                Expect(std::abs(s_submitted_yaw_deg) < 0.5,
                       "P4: newly disabled frame N+1 wrongly inherited previous frame's Pivot delta");
            }
        }
        Prepare();
    }

    // P5: Direct application LocateViews, scalar LocateSpace, and batch
    // LocateSpaces must agree on requested prediction time under both Async and
    // Sequenced Turbo (with Pivot on/off, mixed head+controller batches, and
    // velocities), while internal anchor locates stay clamped to runtime horizon.
    static void CheckScalarAndBatchLocateTimeParity() {
        auto& l = OpenXrLayer::Instance();
        for (const bool sequenced : {false, true}) {
            for (const bool pivot_on : {false, true}) {
                Prepare();
                l.active_session_ = session;
                l.resolved_settings_session_ = session;
                l.resolved_settings_generation_ = l.config_generation_;
                l.internal_view_space_ = view;
                l.tracked_view_spaces_.insert(view);
                l.tracked_local_spaces_.insert(local);
                const XrSpace controller = Handle<XrSpace>(777);
                const XrSpace anchor = Handle<XrSpace>(778);
                l.tracked_local_spaces_.insert(anchor);
                l.resolved_settings_.pivotxr.enabled = pivot_on;
                l.pivotxr_engaged_ = pivot_on;
                l.pivotxr_activation_gain_ = pivot_on ? 1.0 : 0.0;
                if (pivot_on) {
                    l.pivotxr_translation_anchor_ = OpenXrLayer::PivotTranslationAnchor{{0.0f, 1.5f, 0.0f}, anchor};
                }
                const XrTime horizon = 5'000'000'000LL;
                const XrTime app_future = 5'025'000'000LL;
                {
                    std::scoped_lock tlk(l.turbo_mutex_);
                    l.turbo_last_predicted_display_time_ = horizon;
                    l.runtime_latest_wait_prediction_.store(horizon, std::memory_order_release);
                    l.turbo_seq_state_ = sequenced ? OpenXrLayer::TurboSequencedState::kActive
                                                   : OpenXrLayer::TurboSequencedState::kInactive;
                    l.turbo_async_handoff_active_ = !sequenced;
                }

                static XrTime s_views_time = 0;
                static XrTime s_scalar_app_time = 0;
                static XrTime s_batch_app_time = 0;
                static XrTime s_anchor_time = 0;
                s_views_time = s_scalar_app_time = s_batch_app_time = s_anchor_time = 0;

                l.next_locate_views_ = [](XrSession, const XrViewLocateInfo* info, XrViewState* st, uint32_t cap,
                                          uint32_t* cnt, XrView* views) -> XrResult {
                    s_views_time = info->displayTime;
                    st->viewStateFlags =
                        XR_VIEW_STATE_ORIENTATION_VALID_BIT | XR_VIEW_STATE_POSITION_VALID_BIT;
                    *cnt = std::min<uint32_t>(cap, 2);
                    for (uint32_t i = 0; i < *cnt; ++i) {
                        views[i].pose = {{0, 0, 0, 1}, {i == 0 ? -0.03f : 0.03f, 0, 0}};
                        views[i].fov = {-0.8f, 0.8f, 0.8f, -0.8f};
                    }
                    return XR_SUCCESS;
                };
                l.next_locate_space_ = [](XrSpace sp, XrSpace, XrTime t, XrSpaceLocation* out) -> XrResult {
                    if (sp == Handle<XrSpace>(778)) {
                        s_anchor_time = t;
                    } else if (sp == view) {
                        s_scalar_app_time = t;
                    }
                    out->locationFlags =
                        XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT;
                    out->pose = {{0, 0, 0, 1}, {0, 0, 0}};
                    return XR_SUCCESS;
                };
                l.next_locate_spaces_ = [](XrSession, const XrSpacesLocateInfo* info,
                                           XrSpaceLocations* out) -> XrResult {
                    s_batch_app_time = info->time;
                    auto* vels = reinterpret_cast<XrSpaceVelocities*>(out->next);
                    for (uint32_t i = 0; i < info->spaceCount && i < out->locationCount; ++i) {
                        out->locations[i].locationFlags =
                            XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT;
                        out->locations[i].pose = {{0, 0, 0, 1}, {0, 0, 0}};
                        if (vels && vels->velocities && i < vels->velocityCount) {
                            vels->velocities[i].velocityFlags = XR_SPACE_VELOCITY_LINEAR_VALID_BIT;
                            vels->velocities[i].linearVelocity = {0.1f, 0.0f, 0.0f};
                        }
                    }
                    return XR_SUCCESS;
                };

                XrViewLocateInfo vli{XR_TYPE_VIEW_LOCATE_INFO};
                vli.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
                vli.displayTime = app_future;
                vli.space = local;
                XrViewState vst{XR_TYPE_VIEW_STATE};
                XrView vs[2]{{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
                uint32_t vcnt = 0;
                Expect(l.LocateViews(session, &vli, &vst, 2, &vcnt, vs) == XR_SUCCESS, "P5: LocateViews failed");

                XrSpaceLocation sloc{XR_TYPE_SPACE_LOCATION};
                Expect(l.LocateSpace(view, local, app_future, &sloc) == XR_SUCCESS, "P5: LocateSpace failed");

                const XrSpace mixed[2] = {view, controller};
                XrSpacesLocateInfo sli{XR_TYPE_SPACES_LOCATE_INFO};
                sli.baseSpace = local;
                sli.time = app_future;
                sli.spaceCount = 2;
                sli.spaces = mixed;
                XrSpaceVelocityData vdata[2]{};
                XrSpaceVelocities svels{XR_TYPE_SPACE_VELOCITIES};
                svels.velocityCount = 2;
                svels.velocities = vdata;
                XrSpaceLocationData ldata[2]{};
                XrSpaceLocations slocs{XR_TYPE_SPACE_LOCATIONS, &svels};
                slocs.locationCount = 2;
                slocs.locations = ldata;
                Expect(l.LocateSpaces(session, &sli, &slocs, false) == XR_SUCCESS, "P5: LocateSpaces failed");

                Expect(s_views_time == app_future && s_scalar_app_time == app_future &&
                           s_batch_app_time == app_future,
                       "P5: LocateViews, scalar LocateSpace, and batch LocateSpaces must agree on application prediction time");
                if (pivot_on) {
                    Expect(s_anchor_time == horizon,
                           "P5: internal Pivot anchor locate must remain clamped to runtime wait horizon");
                }
            }
        }
        Prepare();
    }
};
}

int main() {
    using Peer = depthxr::PivotGazeTestPeer;
    try {
        Peer::Prepare();
        const auto eye = MakeAction(10);
        const auto gaze = MakeSpace(eye, 20); // Spaces may precede binding suggestions.
        Expect(!Peer::Exempt(gaze), "unbound action must not be guessed to be gaze");
        Bind(eye);
        Expect(Peer::Exempt(gaze), "standard eye binding must identify existing space");
        Expect(Peer::Exempt(MakeSpace(eye, 30, eye_user)), "explicit eyes subaction must preserve gaze");
        Expect(!Peer::Exempt(MakeSpace(eye, 31, 101)), "hand-filtered space must not inherit an action's eye exemption");
        for (auto f : {XrSpaceLocationFlags{0}, XrSpaceLocationFlags{1}, XrSpaceLocationFlags{15}}) {
            flags = f;
            CheckPassThrough(gaze, view);
            CheckPassThrough(view, gaze);
        }
        flags = 15;
        locate_result = XR_ERROR_RUNTIME_FAILURE;
        CheckPassThrough(gaze, view);
        locate_result = XR_SUCCESS;
        Expect(!Peer::Exempt(gaze, local), "world-relative gaze must not use the VIEW-specific exemption");
        CheckPassThrough(gaze, local);
        const auto controller = MakeAction(11, "eye_gaze"); // Name alone is insufficient.
        const auto controller_space = MakeSpace(controller, 21);
        Bind(controller, 99, 100);
        Expect(!Peer::Exempt(controller_space) && Peer::Exempt(gaze), "other profiles must not replace eye bindings");
        Peer::CheckOtherTransforms(controller_space);

        mutation_result = XR_ERROR_RUNTIME_FAILURE;
        Bind(controller);
        Expect(Peer::Exempt(gaze) && !Peer::Exempt(controller_space), "failed binding must preserve classification");
        mutation_result = XR_SUCCESS;
        Bind(controller);
        Expect(!Peer::Exempt(gaze) && Peer::Exempt(controller_space), "successful binding replacement must update spaces");
        Bind(eye);
        Expect(Peer::Exempt(gaze), "rebinding must restore gaze classification");

        mutation_result = XR_ERROR_RUNTIME_FAILURE;
        Dispatch<PFN_xrDestroyAction>("xrDestroyAction")(eye);
        mutation_result = XR_SUCCESS;
        Expect(Peer::Exempt(MakeSpace(eye, 22)), "failed action destruction must retain live identity");
        Dispatch<PFN_xrDestroyAction>("xrDestroyAction")(eye);
        Expect(Peer::Exempt(gaze), "action destruction must preserve still-locatable gaze spaces");
        const auto reused_action = MakeAction(10, "controller");
        const auto reused_space = MakeSpace(reused_action, 23);
        Expect(!Peer::Exempt(reused_space) && Peer::Exempt(gaze), "reused action handle must not alias old resource");
        mutation_result = XR_ERROR_RUNTIME_FAILURE;
        Dispatch<PFN_xrDestroySpace>("xrDestroySpace")(gaze);
        Expect(Peer::Exempt(gaze), "failed space destruction must preserve identity");
        mutation_result = XR_SUCCESS;
        Dispatch<PFN_xrDestroySpace>("xrDestroySpace")(gaze);
        Expect(!Peer::Exempt(MakeSpace(reused_action, 20)), "reused space handle must not retain gaze identity");

        Bind(reused_action);
        Expect(Peer::Exempt(reused_space), "binding must reach spaces created before it");
        Dispatch<PFN_xrDestroyActionSet>("xrDestroyActionSet")(action_set);
        Expect(Peer::Exempt(reused_space), "action-set destruction must preserve referenced resources");
        const auto recreated = MakeAction(10);
        Expect(!Peer::Exempt(MakeSpace(recreated, 24)), "action-set teardown must remove live action handles");
        Bind(recreated);
        Peer::ResetSession();
        Peer::RestoreView();
        Expect(!Peer::Exempt(Handle<XrSpace>(24)), "session reset must forget destroyed spaces");
        Expect(Peer::Exempt(MakeSpace(recreated, 25)), "instance-owned bindings must survive session recreation");
        Peer::ResetInstance();
        Expect(!Peer::Exempt(Handle<XrSpace>(25)), "instance reset must clear gaze identities");
        MakeAction(10);
        Expect(!Peer::Exempt(MakeSpace(Handle<XrAction>(10), 26)), "new instance must not inherit eye bindings");
        Peer::CheckLocateSpacesAndNativeCombinedEye();
        Peer::CheckAnchorDestroyPinnedAcrossLocateSites();
        Peer::CheckOffsetViewSpaceConjugation();
        Peer::CheckNativeVarjoGazePinnedAcrossLiveTrackingSwitch();
        Peer::CheckMidFrameConfigDisablePreservesCorrection();
        Peer::CheckScalarAndBatchLocateTimeParity();
        std::cout << "Pivot eye-gaze dispatch, exact pass-through, non-gaze transforms and lifetime regressions passed\n";
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
