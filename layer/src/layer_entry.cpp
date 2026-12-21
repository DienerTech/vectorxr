#include "depthxr/api_layer_manifests.h"
#include "depthxr/openxr_layer.h"
#include "depthxr/openxr_loader_api_layer.h"

#include "depthxr/crt_failure_report.h"
#include "depthxr/runtime_compatibility.h"
#include "depthxr/spacewarp_probe.h"
#include "depthxr/vulkan_enable_hooks.h"

#include <functional>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <Windows.h>

namespace depthxr {
namespace {

constexpr std::string_view kLayerName = "XR_APILAYER_DIENERTECH_VECTORXR";

std::filesystem::path GetModuleDirectory() {
    HMODULE module = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&GetModuleDirectory),
                            &module)) {
        return {};
    }

    std::wstring buffer(MAX_PATH, L'\0');
    const DWORD length = GetModuleFileNameW(module, buffer.data(), static_cast<DWORD>(buffer.size()));
    buffer.resize(length);
    return std::filesystem::path(buffer).parent_path();
}

// An instance VectorXR passes straight through: its functions are the
// layers' below. VectorXR serves one instance. OpenXR Toolkit and
// Quad-Views-Foveated create a probe instance through the chain before the
// game's, and on a VIVE runtime ("Vive Reality system") never destroy it: the
// probe (no graphics extension, no session) is let go as the game's instance
// is created (OpenXrLayer::RetireIdleInstance), and the game's is VectorXR's.
// An instance created while VectorXR's can have a session passes through.
struct PassThroughInstance {
    PFN_xrGetInstanceProcAddr next_get_instance_proc_addr{};
    PFN_xrDestroyInstance next_destroy_instance{};
};
std::mutex g_pass_through_mutex;
std::unordered_map<XrInstance, PassThroughInstance> g_pass_through_instances;
// The map's size, so the per-frame hooks below skip its lock while it is empty.
std::atomic<std::size_t> g_pass_through_count{0};

void RememberPassThroughInstance(XrInstance instance, const PassThroughInstance& pass_through) {
    std::scoped_lock lock(g_pass_through_mutex);
    g_pass_through_instances[instance] = pass_through;
    g_pass_through_count.store(g_pass_through_instances.size(), std::memory_order_release);
}

void ForgetPassThroughInstance(XrInstance instance) {
    std::scoped_lock lock(g_pass_through_mutex);
    g_pass_through_instances.erase(instance);
    g_pass_through_count.store(g_pass_through_instances.size(), std::memory_order_release);
}

bool FindPassThroughInstance(XrInstance instance, PassThroughInstance* found) {
    if (instance == XR_NULL_HANDLE || g_pass_through_count.load(std::memory_order_acquire) == 0) {
        return false;
    }
    std::scoped_lock lock(g_pass_through_mutex);
    const auto entry = g_pass_through_instances.find(instance);
    if (entry == g_pass_through_instances.end()) {
        return false;
    }
    *found = entry->second;
    return true;
}

XrResult XRAPI_CALL PassThroughDestroyInstance(XrInstance instance) {
    PFN_xrDestroyInstance next_destroy_instance = nullptr;
    {
        std::scoped_lock lock(g_pass_through_mutex);
        const auto entry = g_pass_through_instances.find(instance);
        if (entry != g_pass_through_instances.end()) {
            next_destroy_instance = entry->second.next_destroy_instance;
            g_pass_through_instances.erase(entry);
            g_pass_through_count.store(g_pass_through_instances.size(), std::memory_order_release);
        }
    }
    return next_destroy_instance ? next_destroy_instance(instance) : XR_ERROR_HANDLE_INVALID;
}

// A retired probe's caller may hold VectorXR's functions from before it was
// retired: an instance-level one called with its handle goes to the layers
// below, as the instance's own functions would (true, with their `result`).
template <typename Function, typename... Args>
bool ForwardPassThrough(XrInstance instance, const char* name, XrResult& result, Args... args) {
    PassThroughInstance pass_through;
    if (!FindPassThroughInstance(instance, &pass_through)) {
        return false;
    }
    PFN_xrVoidFunction function = nullptr;
    result = pass_through.next_get_instance_proc_addr(instance, name, &function);
    if (XR_SUCCEEDED(result)) {
        result = function ? reinterpret_cast<Function>(function)(instance, args...) : XR_ERROR_FUNCTION_UNSUPPORTED;
    }
    return true;
}

XrResult XRAPI_CALL DepthxrDestroyInstance(XrInstance instance) {
    PassThroughInstance pass_through;
    if (FindPassThroughInstance(instance, &pass_through)) {
        return PassThroughDestroyInstance(instance);
    }
    return OpenXrLayer::Instance().DestroyInstance(instance);
}

// The handshake census (handshake_census.h): what the application asked, as
// the layer's entry points saw it, and what it got back.
bool ChainHas(const void* next, XrStructureType type) {
    for (auto* node = static_cast<const XrBaseInStructure*>(next); node; node = node->next) {
        if (node->type == type) {
            return true;
        }
    }
    return false;
}

// "capacity=N count=M result=R": a two-call idiom's call.
std::string CensusCounts(uint32_t capacity, const uint32_t* count, XrResult result) {
    return "capacity=" + std::to_string(capacity) + " count=" + (count ? std::to_string(*count) : std::string("null")) +
           " result=" + CensusResult(result);
}

// What a two-call idiom's populating call filled in, named by `name`.
template <typename T, typename Name>
std::string CensusFilled(uint32_t capacity, const uint32_t* count, const T* values, XrResult result, Name name) {
    std::vector<std::string> names;
    if (XR_SUCCEEDED(result) && values && count && capacity > 0) {
        for (uint32_t i = 0; i < std::min(capacity, *count); ++i) {
            names.push_back(name(values[i]));
        }
    }
    return CensusList(names);
}

XrResult XRAPI_CALL DepthxrCreateSession(XrInstance instance,
                                         const XrSessionCreateInfo* create_info,
                                         XrSession* session) {
    if (XrResult result;
        ForwardPassThrough<PFN_xrCreateSession>(instance, "xrCreateSession", result, create_info, session)) {
        return result;
    }
    OpenXrLayer& layer = OpenXrLayer::Instance();
    if (!layer.HandshakeCensusActive()) {
        return layer.CreateSession(instance, create_info, session);
    }
    layer.CensusCall();
    const XrResult result = layer.CreateSession(instance, create_info, session);
    layer.CensusNote("xrCreateSession",
                     (create_info ? "systemId=" + std::to_string(create_info->systemId) +
                                        " createFlags=" + std::to_string(create_info->createFlags) +
                                        " chain=" + CensusChain(create_info->next)
                                  : std::string("createInfo=null")) +
                         " result=" + CensusResult(result));
    layer.CensusFlushProcAddrs("by xrCreateSession");
    return result;
}

XrResult XRAPI_CALL DepthxrDestroySession(XrSession session) {
    return OpenXrLayer::Instance().DestroySession(session);
}

XrResult XRAPI_CALL DepthxrBeginSession(XrSession session, const XrSessionBeginInfo* begin_info) {
    OpenXrLayer& layer = OpenXrLayer::Instance();
    if (!layer.HandshakeCensusActive()) {
        return layer.BeginSession(session, begin_info);
    }
    layer.CensusCall();
    const XrResult result = layer.BeginSession(session, begin_info);
    layer.CensusNote("xrBeginSession",
                     (begin_info ? "primaryViewConfiguration=" +
                                       CensusViewConfigurationType(begin_info->primaryViewConfigurationType) +
                                       " chain=" + CensusChain(begin_info->next)
                                 : std::string("beginInfo=null")) +
                         " result=" + CensusResult(result));
    layer.CensusFlushProcAddrs("by xrBeginSession");
    return result;
}

XrResult XRAPI_CALL DepthxrEndSession(XrSession session) {
    return OpenXrLayer::Instance().EndSession(session);
}

XrResult XRAPI_CALL DepthxrAttachSessionActionSets(XrSession session,
                                                   const XrSessionActionSetsAttachInfo* attach_info) {
    return OpenXrLayer::Instance().AttachSessionActionSets(session, attach_info);
}

XrResult XRAPI_CALL DepthxrSyncActions(XrSession session, const XrActionsSyncInfo* sync_info) {
    return OpenXrLayer::Instance().SyncActions(session, sync_info);
}

XrResult XRAPI_CALL DepthxrWaitFrame(XrSession session,
                                     const XrFrameWaitInfo* frame_wait_info,
                                     XrFrameState* frame_state) {
    return OpenXrLayer::Instance().WaitFrame(session, frame_wait_info, frame_state);
}

XrResult XRAPI_CALL DepthxrBeginFrame(XrSession session, const XrFrameBeginInfo* frame_begin_info) {
    return OpenXrLayer::Instance().BeginFrame(session, frame_begin_info);
}

XrResult XRAPI_CALL DepthxrEndFrame(XrSession session, const XrFrameEndInfo* frame_end_info) {
    return OpenXrLayer::Instance().EndFrame(session, frame_end_info);
}

XrResult XRAPI_CALL DepthxrGetSystemProperties(XrInstance instance,
                                               XrSystemId system_id,
                                               XrSystemProperties* properties) {
    if (XrResult result;
        ForwardPassThrough<PFN_xrGetSystemProperties>(instance, "xrGetSystemProperties", result, system_id,
                                                      properties)) {
        return result;
    }
    OpenXrLayer& layer = OpenXrLayer::Instance();
    if (!layer.HandshakeCensusActive()) {
        return layer.GetSystemProperties(instance, system_id, properties);
    }
    layer.CensusCall();
    const XrResult result = layer.GetSystemProperties(instance, system_id, properties);
    // Every call that chains XrSystemSpaceWarpPropertiesFB (the first 16).
    layer.CensusNote("xrGetSystemProperties", DescribeSystemProperties(system_id, properties, result),
                     properties && ChainHas(properties->next, XR_TYPE_SYSTEM_SPACE_WARP_PROPERTIES_FB));
    return result;
}

XrResult XRAPI_CALL DepthxrEnumerateEnvironmentBlendModes(
    XrInstance instance,
    XrSystemId system_id,
    XrViewConfigurationType view_configuration_type,
    uint32_t environment_blend_mode_capacity_input,
    uint32_t* environment_blend_mode_count_output,
    XrEnvironmentBlendMode* environment_blend_modes) {
    if (XrResult result;
        ForwardPassThrough<PFN_xrEnumerateEnvironmentBlendModes>(instance, "xrEnumerateEnvironmentBlendModes", result,
                                                                 system_id, view_configuration_type,
                                                                 environment_blend_mode_capacity_input,
                                                                 environment_blend_mode_count_output,
                                                                 environment_blend_modes)) {
        return result;
    }
    OpenXrLayer& layer = OpenXrLayer::Instance();
    if (layer.HandshakeCensusActive()) {
        layer.CensusCall();
    }
    const XrResult result = layer.EnumerateEnvironmentBlendModes(instance,
                                                                system_id,
                                                                view_configuration_type,
                                                                environment_blend_mode_capacity_input,
                                                                environment_blend_mode_count_output,
                                                                environment_blend_modes);
    if (layer.HandshakeCensusActive()) {
        layer.CensusNote("xrEnumerateEnvironmentBlendModes",
                         "viewConfiguration=" + CensusViewConfigurationType(view_configuration_type) + " " +
                             CensusCounts(environment_blend_mode_capacity_input, environment_blend_mode_count_output,
                                          result) +
                             " modes=" +
                             CensusFilled(environment_blend_mode_capacity_input, environment_blend_mode_count_output,
                                          environment_blend_modes, result, CensusBlendMode));
    }
    return result;
}

XrResult XRAPI_CALL DepthxrEnumerateViewConfigurations(XrInstance instance,
                                                       XrSystemId system_id,
                                                       uint32_t view_configuration_type_capacity_input,
                                                       uint32_t* view_configuration_type_count_output,
                                                       XrViewConfigurationType* view_configuration_types) {
    if (XrResult result;
        ForwardPassThrough<PFN_xrEnumerateViewConfigurations>(instance, "xrEnumerateViewConfigurations", result,
                                                              system_id, view_configuration_type_capacity_input,
                                                              view_configuration_type_count_output,
                                                              view_configuration_types)) {
        return result;
    }
    OpenXrLayer& layer = OpenXrLayer::Instance();
    if (layer.HandshakeCensusActive()) {
        layer.CensusCall();
    }
    const XrResult result = layer.EnumerateViewConfigurations(instance,
                                                             system_id,
                                                             view_configuration_type_capacity_input,
                                                             view_configuration_type_count_output,
                                                             view_configuration_types);
    if (layer.HandshakeCensusActive()) {
        layer.CensusNote("xrEnumerateViewConfigurations",
                         CensusCounts(view_configuration_type_capacity_input, view_configuration_type_count_output,
                                      result) +
                             " types=" +
                             CensusFilled(view_configuration_type_capacity_input, view_configuration_type_count_output,
                                          view_configuration_types, result, CensusViewConfigurationType));
    }
    return result;
}

XrResult XRAPI_CALL DepthxrGetViewConfigurationProperties(
    XrInstance instance,
    XrSystemId system_id,
    XrViewConfigurationType view_configuration_type,
    XrViewConfigurationProperties* configuration_properties) {
    if (XrResult result;
        ForwardPassThrough<PFN_xrGetViewConfigurationProperties>(instance, "xrGetViewConfigurationProperties", result,
                                                                 system_id, view_configuration_type,
                                                                 configuration_properties)) {
        return result;
    }
    OpenXrLayer& layer = OpenXrLayer::Instance();
    if (!layer.HandshakeCensusActive()) {
        return layer.GetViewConfigurationProperties(instance, system_id, view_configuration_type,
                                                    configuration_properties);
    }
    layer.CensusCall();
    const XrResult result =
        layer.GetViewConfigurationProperties(instance, system_id, view_configuration_type, configuration_properties);
    std::string detail =
        "viewConfiguration=" + CensusViewConfigurationType(view_configuration_type) + " result=" + CensusResult(result);
    if (XR_SUCCEEDED(result) && configuration_properties) {
        detail += " answered=" + CensusViewConfigurationType(configuration_properties->viewConfigurationType) +
                  " fovMutable=" + std::to_string(configuration_properties->fovMutable) +
                  " chain=" + CensusChain(configuration_properties->next);
    }
    layer.CensusNote("xrGetViewConfigurationProperties", detail);
    return result;
}

XrResult XRAPI_CALL DepthxrEnumerateViewConfigurationViews(XrInstance instance,
                                                          XrSystemId system_id,
                                                          XrViewConfigurationType view_configuration_type,
                                                          uint32_t view_capacity_input,
                                                          uint32_t* view_count_output,
                                                          XrViewConfigurationView* views) {
    if (XrResult result;
        ForwardPassThrough<PFN_xrEnumerateViewConfigurationViews>(instance, "xrEnumerateViewConfigurationViews", result,
                                                                  system_id, view_configuration_type,
                                                                  view_capacity_input, view_count_output, views)) {
        return result;
    }
    OpenXrLayer& layer = OpenXrLayer::Instance();
    if (!layer.HandshakeCensusActive()) {
        return layer.EnumerateViewConfigurationViews(instance, system_id, view_configuration_type,
                                                     view_capacity_input, view_count_output, views);
    }
    layer.CensusCall();
    const XrResult result = layer.EnumerateViewConfigurationViews(instance, system_id, view_configuration_type,
                                                                  view_capacity_input, view_count_output, views);
    layer.CensusNote("xrEnumerateViewConfigurationViews",
                     DescribeViewConfigurationViews(view_configuration_type, view_capacity_input, view_count_output,
                                                    views, result));
    return result;
}

XrResult XRAPI_CALL DepthxrGetVisibilityMaskKHR(XrSession session,
                                                XrViewConfigurationType view_configuration_type,
                                                uint32_t view_index,
                                                XrVisibilityMaskTypeKHR visibility_mask_type,
                                                XrVisibilityMaskKHR* visibility_mask) {
    return OpenXrLayer::Instance().GetVisibilityMaskKHR(
        session, view_configuration_type, view_index, visibility_mask_type, visibility_mask);
}

XrResult XRAPI_CALL DepthxrEnumerateSwapchainFormats(XrSession session,
                                                     uint32_t format_capacity_input,
                                                     uint32_t* format_count_output,
                                                     int64_t* formats) {
    OpenXrLayer& layer = OpenXrLayer::Instance();
    if (!layer.HandshakeCensusActive()) {
        return layer.EnumerateSwapchainFormats(session, format_capacity_input, format_count_output, formats);
    }
    layer.CensusCall();
    const XrResult result =
        layer.EnumerateSwapchainFormats(session, format_capacity_input, format_count_output, formats);
    if (XR_SUCCEEDED(result) && formats && format_count_output && format_capacity_input > 0) {
        layer.CensusSwapchainFormats(formats, std::min(format_capacity_input, *format_count_output));
    }
    const bool dxgi = layer.CensusDxgiFormats();
    layer.CensusNote("xrEnumerateSwapchainFormats",
                     CensusCounts(format_capacity_input, format_count_output, result) + " formats=" +
                         CensusFilled(format_capacity_input, format_count_output, formats, result,
                                      [dxgi](int64_t format) { return CensusSwapchainFormat(format, dxgi); }));
    return result;
}

XrResult XRAPI_CALL DepthxrCreateSwapchain(XrSession session,
                                           const XrSwapchainCreateInfo* create_info,
                                           XrSwapchain* swapchain) {
    return OpenXrLayer::Instance().CreateSwapchain(session, create_info, swapchain);
}

XrResult XRAPI_CALL DepthxrDestroySwapchain(XrSwapchain swapchain) {
    return OpenXrLayer::Instance().DestroySwapchain(swapchain);
}

XrResult XRAPI_CALL DepthxrEnumerateSwapchainImages(XrSwapchain swapchain,
                                                    uint32_t image_capacity_input,
                                                    uint32_t* image_count_output,
                                                    XrSwapchainImageBaseHeader* images) {
    return OpenXrLayer::Instance().EnumerateSwapchainImages(
        swapchain, image_capacity_input, image_count_output, images);
}

XrResult XRAPI_CALL DepthxrAcquireSwapchainImage(XrSwapchain swapchain,
                                                 const XrSwapchainImageAcquireInfo* acquire_info,
                                                 uint32_t* index) {
    return OpenXrLayer::Instance().AcquireSwapchainImage(swapchain, acquire_info, index);
}

XrResult XRAPI_CALL DepthxrWaitSwapchainImage(XrSwapchain swapchain,
                                              const XrSwapchainImageWaitInfo* wait_info) {
    return OpenXrLayer::Instance().WaitSwapchainImage(swapchain, wait_info);
}

XrResult XRAPI_CALL DepthxrReleaseSwapchainImage(XrSwapchain swapchain,
                                                 const XrSwapchainImageReleaseInfo* release_info) {
    return OpenXrLayer::Instance().ReleaseSwapchainImage(swapchain, release_info);
}

XrResult XRAPI_CALL DepthxrEnumerateReferenceSpaces(XrSession session,
                                                   uint32_t space_capacity_input,
                                                   uint32_t* space_count_output,
                                                   XrReferenceSpaceType* spaces) {
    OpenXrLayer& layer = OpenXrLayer::Instance();
    if (!layer.HandshakeCensusActive()) {
        return layer.EnumerateReferenceSpaces(session, space_capacity_input, space_count_output, spaces);
    }
    layer.CensusCall();
    const XrResult result = layer.EnumerateReferenceSpaces(session, space_capacity_input, space_count_output, spaces);
    layer.CensusNote("xrEnumerateReferenceSpaces",
                     CensusCounts(space_capacity_input, space_count_output, result) + " spaces=" +
                         CensusFilled(space_capacity_input, space_count_output, spaces, result, CensusReferenceSpace));
    return result;
}

XrResult XRAPI_CALL DepthxrGetReferenceSpaceBoundsRect(XrSession session,
                                                       XrReferenceSpaceType reference_space_type,
                                                       XrExtent2Df* bounds) {
    return OpenXrLayer::Instance().GetReferenceSpaceBoundsRect(session, reference_space_type, bounds);
}

XrResult XRAPI_CALL DepthxrCreateReferenceSpace(XrSession session,
                                                const XrReferenceSpaceCreateInfo* create_info,
                                                XrSpace* space) {
    OpenXrLayer& layer = OpenXrLayer::Instance();
    if (!layer.HandshakeCensusActive()) {
        return layer.CreateReferenceSpace(session, create_info, space);
    }
    layer.CensusCall();
    const XrResult result = layer.CreateReferenceSpace(session, create_info, space);
    layer.CensusNote("xrCreateReferenceSpace",
                     (create_info ? "type=" + CensusReferenceSpace(create_info->referenceSpaceType) +
                                        " chain=" + CensusChain(create_info->next)
                                  : std::string("createInfo=null")) +
                         " result=" + CensusResult(result));
    return result;
}

// The functions only the census hooks: the runtime's (CensusNext), with
// what the application asked and got logged.
template <typename F>
F CensusNextFunction(OpenXrLayer::CensusFunction function) {
    return reinterpret_cast<F>(OpenXrLayer::Instance().CensusNext(function));
}

XrResult XRAPI_CALL CensusGetInstanceProperties(XrInstance instance, XrInstanceProperties* properties) {
    if (XrResult result;
        ForwardPassThrough<PFN_xrGetInstanceProperties>(instance, "xrGetInstanceProperties", result, properties)) {
        return result;
    }
    const auto next =
        CensusNextFunction<PFN_xrGetInstanceProperties>(OpenXrLayer::CensusFunction::kGetInstanceProperties);
    if (!next) {
        return XR_ERROR_FUNCTION_UNSUPPORTED;
    }
    OpenXrLayer& layer = OpenXrLayer::Instance();
    layer.CensusCall();
    const XrResult result = next(instance, properties);
    std::string detail = "result=" + CensusResult(result);
    if (properties) {
        detail += " chain=" + CensusChain(properties->next);
        if (XR_SUCCEEDED(result)) {
            detail += " runtimeName=" + CensusQuoted(properties->runtimeName, XR_MAX_RUNTIME_NAME_SIZE) +
                      " runtimeVersion=" + CensusVersion(properties->runtimeVersion);
        }
    }
    layer.CensusNote("xrGetInstanceProperties", detail);
    return result;
}

XrResult XRAPI_CALL CensusGetSystem(XrInstance instance, const XrSystemGetInfo* get_info, XrSystemId* system_id) {
    if (XrResult result;
        ForwardPassThrough<PFN_xrGetSystem>(instance, "xrGetSystem", result, get_info, system_id)) {
        return result;
    }
    const auto next = CensusNextFunction<PFN_xrGetSystem>(OpenXrLayer::CensusFunction::kGetSystem);
    if (!next) {
        return XR_ERROR_FUNCTION_UNSUPPORTED;
    }
    OpenXrLayer& layer = OpenXrLayer::Instance();
    layer.CensusCall();
    const XrResult result = next(instance, get_info, system_id);
    layer.CensusNote("xrGetSystem",
                     (get_info ? "formFactor=" + CensusFormFactor(get_info->formFactor) +
                                     " chain=" + CensusChain(get_info->next)
                               : std::string("getInfo=null")) +
                         " result=" + CensusResult(result) +
                         (XR_SUCCEEDED(result) && system_id ? " systemId=" + std::to_string(*system_id) : ""));
    return result;
}

XrResult XRAPI_CALL CensusEnumerateDisplayRefreshRates(XrSession session, uint32_t capacity, uint32_t* count,
                                                       float* rates) {
    const auto next = CensusNextFunction<PFN_xrEnumerateDisplayRefreshRatesFB>(
        OpenXrLayer::CensusFunction::kEnumerateDisplayRefreshRates);
    if (!next) {
        return XR_ERROR_FUNCTION_UNSUPPORTED;
    }
    OpenXrLayer& layer = OpenXrLayer::Instance();
    layer.CensusCall();
    const XrResult result = next(session, capacity, count, rates);
    layer.CensusNote("xrEnumerateDisplayRefreshRatesFB",
                     CensusCounts(capacity, count, result) + " rates=" +
                         CensusFilled(capacity, count, rates, result,
                                      [](float rate) { return std::to_string(rate); }));
    return result;
}

XrResult XRAPI_CALL CensusGetDisplayRefreshRate(XrSession session, float* rate) {
    const auto next =
        CensusNextFunction<PFN_xrGetDisplayRefreshRateFB>(OpenXrLayer::CensusFunction::kGetDisplayRefreshRate);
    if (!next) {
        return XR_ERROR_FUNCTION_UNSUPPORTED;
    }
    OpenXrLayer& layer = OpenXrLayer::Instance();
    layer.CensusCall();
    const XrResult result = next(session, rate);
    layer.CensusNote("xrGetDisplayRefreshRateFB",
                     "result=" + CensusResult(result) +
                         (XR_SUCCEEDED(result) && rate ? " rate=" + std::to_string(*rate) : ""));
    return result;
}

XrResult XRAPI_CALL CensusRequestDisplayRefreshRate(XrSession session, float rate) {
    const auto next = CensusNextFunction<PFN_xrRequestDisplayRefreshRateFB>(
        OpenXrLayer::CensusFunction::kRequestDisplayRefreshRate);
    if (!next) {
        return XR_ERROR_FUNCTION_UNSUPPORTED;
    }
    OpenXrLayer& layer = OpenXrLayer::Instance();
    layer.CensusCall();
    const XrResult result = next(session, rate);
    layer.CensusNote("xrRequestDisplayRefreshRateFB",
                     "rate=" + std::to_string(rate) + " result=" + CensusResult(result));
    return result;
}

// The census's own hook for `name`, if it has one, and its slot.
PFN_xrVoidFunction CensusHook(std::string_view name, OpenXrLayer::CensusFunction& function) {
    using Function = OpenXrLayer::CensusFunction;
    struct Hook {
        std::string_view name;
        Function function;
        PFN_xrVoidFunction hook;
    };
    static const Hook kHooks[] = {
        {"xrGetInstanceProperties", Function::kGetInstanceProperties,
         reinterpret_cast<PFN_xrVoidFunction>(CensusGetInstanceProperties)},
        {"xrGetSystem", Function::kGetSystem, reinterpret_cast<PFN_xrVoidFunction>(CensusGetSystem)},
        {"xrEnumerateDisplayRefreshRatesFB", Function::kEnumerateDisplayRefreshRates,
         reinterpret_cast<PFN_xrVoidFunction>(CensusEnumerateDisplayRefreshRates)},
        {"xrGetDisplayRefreshRateFB", Function::kGetDisplayRefreshRate,
         reinterpret_cast<PFN_xrVoidFunction>(CensusGetDisplayRefreshRate)},
        {"xrRequestDisplayRefreshRateFB", Function::kRequestDisplayRefreshRate,
         reinterpret_cast<PFN_xrVoidFunction>(CensusRequestDisplayRefreshRate)},
    };
    for (const Hook& hook : kHooks) {
        if (hook.name == name) {
            function = hook.function;
            return hook.hook;
        }
    }
    return nullptr;
}

XrResult XRAPI_CALL DepthxrDestroySpace(XrSpace space) {
    return OpenXrLayer::Instance().DestroySpace(space);
}

XrResult XRAPI_CALL DepthxrCreateActionSet(XrInstance instance,
                                           const XrActionSetCreateInfo* info,
                                           XrActionSet* action_set) {
    if (XrResult result;
        ForwardPassThrough<PFN_xrCreateActionSet>(instance, "xrCreateActionSet", result, info, action_set)) {
        return result;
    }
    return OpenXrLayer::Instance().CreateActionSet(instance, info, action_set);
}
XrResult XRAPI_CALL DepthxrCreateAction(XrActionSet set, const XrActionCreateInfo* info, XrAction* action) {
    return OpenXrLayer::Instance().CreateAction(set, info, action);
}
XrResult XRAPI_CALL DepthxrDestroyAction(XrAction action) {
    return OpenXrLayer::Instance().DestroyAction(action);
}
XrResult XRAPI_CALL DepthxrDestroyActionSet(XrActionSet set) {
    return OpenXrLayer::Instance().DestroyActionSet(set);
}
XrResult XRAPI_CALL DepthxrSuggestInteractionProfileBindings(XrInstance instance, const XrInteractionProfileSuggestedBinding* bindings) {
    if (XrResult result;
        ForwardPassThrough<PFN_xrSuggestInteractionProfileBindings>(instance, "xrSuggestInteractionProfileBindings", result,
                                                                    bindings)) {
        return result;
    }
    return OpenXrLayer::Instance().SuggestInteractionProfileBindings(instance, bindings);
}
XrResult XRAPI_CALL DepthxrCreateActionSpace(XrSession session, const XrActionSpaceCreateInfo* info, XrSpace* space) {
    return OpenXrLayer::Instance().CreateActionSpace(session, info, space);
}

XrResult XRAPI_CALL DepthxrPollEvent(XrInstance instance, XrEventDataBuffer* event_data) {
    if (XrResult result;
        ForwardPassThrough<PFN_xrPollEvent>(instance, "xrPollEvent", result, event_data)) {
        return result;
    }
    return OpenXrLayer::Instance().PollEvent(instance, event_data);
}

XrResult XRAPI_CALL DepthxrLocateSpace(XrSpace space,
                                       XrSpace base_space,
                                       XrTime time,
                                       XrSpaceLocation* location) {
    return OpenXrLayer::Instance().LocateSpace(space, base_space, time, location);
}

XrResult XRAPI_CALL DepthxrLocateSpaces(XrSession session,
                                        const XrSpacesLocateInfo* locate_info,
                                        XrSpaceLocations* space_locations) {
    return OpenXrLayer::Instance().LocateSpaces(session, locate_info, space_locations, false);
}

XrResult XRAPI_CALL DepthxrLocateSpacesKHR(XrSession session,
                                           const XrSpacesLocateInfoKHR* locate_info,
                                           XrSpaceLocationsKHR* space_locations) {
    return OpenXrLayer::Instance().LocateSpaces(session, locate_info, space_locations, true);
}

XrResult XRAPI_CALL DepthxrLocateViews(XrSession session,
                                       const XrViewLocateInfo* view_locate_info,
                                       XrViewState* view_state,
                                       uint32_t view_capacity_input,
                                       uint32_t* view_count_output,
                                       XrView* views) {
    return OpenXrLayer::Instance().LocateViews(
        session, view_locate_info, view_state, view_capacity_input, view_count_output, views);
}

bool IsLayerOwnedExtension(std::string_view extension_name) {
    return extension_name == XR_VARJO_QUAD_VIEWS_EXTENSION_NAME ||
           extension_name == XR_VARJO_FOVEATED_RENDERING_EXTENSION_NAME;
}

bool ExtensionListContains(const std::vector<const char*>& extensions, std::string_view extension_name) {
    return std::find_if(extensions.begin(), extensions.end(), [&](const char* candidate) {
               return candidate && std::string_view(candidate) == extension_name;
           }) != extensions.end();
}

bool ApplicationRequestedExtension(const XrInstanceCreateInfo* create_info, std::string_view extension_name) {
    if (!create_info || !create_info->enabledExtensionNames) {
        return false;
    }

    for (uint32_t i = 0; i < create_info->enabledExtensionCount; ++i) {
        const char* candidate = create_info->enabledExtensionNames[i];
        if (candidate && std::string_view(candidate) == extension_name) {
            return true;
        }
    }
    return false;
}

// Single authoritative pre-instance extension probe used by native Varjo
// forwarding, synthesized-quadviews gaze setup, and startup diagnostics.
struct RuntimeExtensionScan {
    bool ran{false};
    bool complete{false};
    const char* detail{"not-run"};
    XrResult result{XR_SUCCESS};
    uint32_t count{0};
    std::vector<std::string> names;

    bool Contains(std::string_view extension_name) const {
        return std::find(names.begin(), names.end(), extension_name) != names.end();
    }
};

std::string LayerName(const XrApiLayerNextInfo& info) {
    return std::string(info.layerName, strnlen(info.layerName, XR_MAX_API_LAYER_NAME_SIZE));
}

// Layers built from mbucchia's OpenXR API layer template (OpenXR Toolkit,
// Quad-Views-Foveated, and community XR_APILAYER_NOVENDOR_* layers including
// XR_APILAYER_NOVENDOR_OBSMirror) and OFXR-Bridge layers
// (XR_APILAYER_XRFrameBridge*, XR_APILAYER_OFXR*) can fault or refuse calls
// when asked for a function before their own instance exists: VectorXR anywhere
// above one never probes the runtime's extensions that way, since a forwarding
// layer between them (OpenKneeboard) passes the probe down to it.
bool LayerBelowNeedsAnInstance(const XrApiLayerNextInfo* next_info) {
    for (const XrApiLayerNextInfo* below = next_info ? next_info->next : nullptr; below; below = below->next) {
        const std::string name = LayerName(*below);
        if (name.starts_with("XR_APILAYER_MBUCCHIA_") || name.starts_with("XR_APILAYER_NOVENDOR_") ||
            name.starts_with("XR_APILAYER_OFXR") || name.starts_with("XR_APILAYER_XRFrameBridge")) {
            return true;
        }
    }
    return false;
}

// OpenXR Toolkit's own bypass for an application: a nonzero DWORD "bypass"
// under HKCU\SOFTWARE\OpenXR_Toolkit\<application name>, or a Chromium engine.
bool OpenXrToolkitBypasses(const XrInstanceCreateInfo& create_info) {
    if (std::string_view(create_info.applicationInfo.engineName) == "Chromium") {
        return true;
    }
    const std::string name(create_info.applicationInfo.applicationName,
                           strnlen(create_info.applicationInfo.applicationName, XR_MAX_APPLICATION_NAME_SIZE));
    const int length = MultiByteToWideChar(CP_UTF8, 0, name.data(), static_cast<int>(name.size()), nullptr, 0);
    std::wstring key = L"SOFTWARE\\OpenXR_Toolkit\\";
    if (length > 0) {
        std::wstring wide(static_cast<std::size_t>(length), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, name.data(), static_cast<int>(name.size()), wide.data(), length);
        key += wide;
    }
    DWORD bypass = 0;
    DWORD size = sizeof(bypass);
    return RegGetValueW(HKEY_CURRENT_USER, key.c_str(), L"bypass", RRF_RT_REG_DWORD, nullptr, &bypass, &size) ==
               ERROR_SUCCESS &&
           bypass != 0;
}

// Whether a layer that is not below VectorXR is in this process's chain all
// the same, which puts it above: by its name in the manifests of the enabled
// implicit layers (with the library its manifest names loaded), in
// XR_ENABLE_API_LAYERS, or in the layers the application asked for. A
// layer's DLL can have any name, so `usual_library` (the name its releases
// ship with) is only the last thing looked for.
bool LayerEnabledAbove(const XrInstanceCreateInfo* create_info, const std::function<bool(std::string_view)>& matches,
                       const wchar_t* usual_library) {
    std::vector<std::string> explicit_names;
    {
        wchar_t value[4096];
        const DWORD length = GetEnvironmentVariableW(L"XR_ENABLE_API_LAYERS", value, static_cast<DWORD>(std::size(value)));
        if (length > 0 && length < std::size(value)) {
            std::string narrow;
            for (DWORD i = 0; i < length; ++i) narrow.push_back(value[i] < 0x80 ? static_cast<char>(value[i]) : '?');
            explicit_names = depthxr::ExplicitApiLayerNames(narrow);
        }
    }
    for (uint32_t i = 0; create_info && create_info->enabledApiLayerNames && i < create_info->enabledApiLayerCount; ++i) {
        if (create_info->enabledApiLayerNames[i]) explicit_names.emplace_back(create_info->enabledApiLayerNames[i]);
    }
    const auto loaded = [](const std::wstring& library) {
        HMODULE module = nullptr;
        return !library.empty() &&
               GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, library.c_str(), &module) != FALSE;
    };
    const auto environment = [](const std::string& variable) {
        return GetEnvironmentVariableA(variable.c_str(), nullptr, 0) != 0 || GetLastError() != ERROR_ENVVAR_NOT_FOUND;
    };
    if (depthxr::ApiLayerEnabled(depthxr::EnumerateImplicitApiLayers(), explicit_names, matches, loaded, environment)) {
        return true;
    }
    return usual_library && GetModuleHandleW(usual_library) != nullptr;
}

// Quad-Views-Foveated, above or below VectorXR, as for the Toolkit: support
// can then tell who does the quad views.
std::string QuadViewsFoveatedPosition(const XrInstanceCreateInfo* create_info, const XrApiLayerNextInfo* next_info) {
    constexpr std::string_view kName = "XR_APILAYER_MBUCCHIA_quad_views_foveated";
    for (const XrApiLayerNextInfo* below = next_info ? next_info->next : nullptr; below; below = below->next) {
        if (LayerName(*below) == kName) {
            return "below";
        }
    }
    return LayerEnabledAbove(create_info, [&](std::string_view name) { return name == kName; },
                             L"XR_APILAYER_MBUCCHIA_quad_views_foveated.dll")
               ? "above"
               : "absent";
}

// Quad-Views-Foveated's DLL in this process: the one its enabled manifest
// names, else the usual name; null when neither is loaded.
HMODULE QuadViewsFoveatedModule() {
    constexpr std::string_view kName = "XR_APILAYER_MBUCCHIA_quad_views_foveated";
    for (const depthxr::ImplicitApiLayer& layer : depthxr::EnumerateImplicitApiLayers()) {
        HMODULE module = nullptr;
        if (layer.manifest.name == kName && !layer.library.empty() &&
            GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, layer.library.c_str(), &module)) {
            return module;
        }
    }
    return GetModuleHandleW(L"XR_APILAYER_MBUCCHIA_quad_views_foveated.dll");
}

// Whether Quad-Views-Foveated's settings may override a stereo application's
// field of view (fov_tangent_x / fov_tangent_y), from the files it reads
// them from: the settings.cfg beside its DLL, then the one in its folder
// under %LOCALAPPDATA%. Only read, never written. True when either cannot
// be judged.
bool QuadViewsFoveatedMayOverrideFov(HMODULE module) {
    wchar_t path[MAX_PATH * 4];
    const DWORD length = module ? GetModuleFileNameW(module, path, static_cast<DWORD>(std::size(path))) : 0;
    if (length == 0 || length >= std::size(path)) {
        return true;
    }
    const std::filesystem::path library(std::wstring(path, length));
    wchar_t local_app_data[MAX_PATH * 4];
    const DWORD local_length =
        GetEnvironmentVariableW(L"LOCALAPPDATA", local_app_data, static_cast<DWORD>(std::size(local_app_data)));
    if (local_length == 0 || local_length >= std::size(local_app_data)) {
        return true;
    }
    const std::filesystem::path files[] = {
        library.parent_path() / L"settings.cfg",
        std::filesystem::path(std::wstring(local_app_data, local_length)) / L"Quad-Views-Foveated" / L"settings.cfg"};
    for (const std::filesystem::path& file : files) {
        if (GetFileAttributesW(file.c_str()) == INVALID_FILE_ATTRIBUTES) {
            const DWORD error = GetLastError();
            if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND) {
                continue; // it finds none there either
            }
            return true;
        }
        std::ifstream stream(file, std::ios::binary);
        if (!stream) {
            return true;
        }
        constexpr std::size_t kLargest = 1024 * 1024;
        std::string text(kLargest + 1, '\0');
        stream.read(text.data(), static_cast<std::streamsize>(text.size()));
        text.resize(static_cast<std::size_t>(stream.gcount()));
        if (text.size() > kLargest || depthxr::QuadViewsFoveatedSettingsOverrideFov(text)) {
            return true;
        }
    }
    return false;
}

// Cheeky Foveated DLSS's OpenXR layer (its manifest's and DLL's name), above
// or below VectorXR. It provides its own quad views over a stereo runtime
// (it takes XR_VARJO_quad_views off the request it sends on, and treats an
// OpenXR 1.1 application as able to select them), its own frame generation
// and a DLSS-NR pass on the submitted images.
std::string CheekyFoveatedDlssLayerPosition(const XrApiLayerNextInfo* next_info) {
    for (const XrApiLayerNextInfo* below = next_info ? next_info->next : nullptr; below; below = below->next) {
        if (LayerName(*below) == "XR_APILAYER_CHEEKY_foveated_dlss") {
            return "below";
        }
    }
    return GetModuleHandleW(L"CheekyOpenXRLayer.dll") ? "above" : "absent";
}

bool IsOfxrBridgeLayerName(std::string_view name) {
    return name.starts_with("XR_APILAYER_XRFrameBridge") || name.starts_with("XR_APILAYER_OFXR");
}

std::string OfxrBridgeLayerPosition(const XrInstanceCreateInfo* create_info, const XrApiLayerNextInfo* next_info,
                                    std::string& matched_name) {
    matched_name.clear();
    for (const XrApiLayerNextInfo* below = next_info ? next_info->next : nullptr; below; below = below->next) {
        const std::string name = LayerName(*below);
        if (IsOfxrBridgeLayerName(name)) {
            matched_name = name;
            return "below";
        }
    }
    if (LayerEnabledAbove(
            create_info,
            [&](std::string_view name) {
                if (IsOfxrBridgeLayerName(name)) {
                    if (matched_name.empty()) matched_name = std::string(name);
                    return true;
                }
                return false;
            },
            nullptr)) {
        if (matched_name.empty()) matched_name = "OFXR-Bridge";
        return "above";
    }
    return "absent";
}

// Cheeky's in-game DLSS integration (standalone dxgi.dll/version.dll proxy,
// ReShade add-on, OptiScaler ASI or UEVR plugin), loaded before the game's
// OpenXR instance. It hooks the game's NGX/Streamline DLSS calls and
// Direct3D 12 command queues; VectorXR does not touch those.
std::string CheekyFoveatedDlssModules() {
    std::string modules;
    for (const wchar_t* name : {L"CheekyFoveatedDLSSHost.dll", L"CheekyFoveatedDLSSRuntime.dll",
                                L"CheekyFoveatedDLSS.dll", L"CheekyFoveatedDLSS.addon64", L"CheekyFoveatedDLSS.asi"}) {
        if (GetModuleHandleW(name)) {
            if (!modules.empty()) {
                modules += ' ';
            }
            for (const wchar_t* c = name; *c; ++c) {
                modules += static_cast<char>(*c);
            }
        }
    }
    return modules;
}

// The loader loads every layer's library before it creates the chain, so a
// loaded Toolkit that is not below VectorXR is above it.
std::string OpenXrToolkitPosition(const XrInstanceCreateInfo& create_info, const XrApiLayerNextInfo* next_info) {
    for (const XrApiLayerNextInfo* below = next_info ? next_info->next : nullptr; below; below = below->next) {
        if (LayerName(*below) == "XR_APILAYER_MBUCCHIA_toolkit") {
            return OpenXrToolkitBypasses(create_info) ? "below-bypassed" : "below";
        }
    }
    if (!GetModuleHandleW(L"XR_APILAYER_MBUCCHIA_toolkit.dll")) {
        return "absent";
    }
    return OpenXrToolkitBypasses(create_info) ? "above-bypassed" : "above";
}

// mledour's OpenXR-Layer-crop-fov (XR_APILAYER_MLEDOUR_fov_crop), which
// changes the FOV and the recommended view sizes itself: Performance Crop
// stays off beside it. Above VectorXR it is not in the chain VectorXR is
// handed: it is found by its layer name among the enabled layers' manifests
// (LayerEnabledAbove), whatever its DLL is called.
std::string FovCropLayerPosition(const XrInstanceCreateInfo* create_info, const XrApiLayerNextInfo* next_info) {
    for (const XrApiLayerNextInfo* below = next_info ? next_info->next : nullptr; below; below = below->next) {
        if (depthxr::IsFovCropLayerName(LayerName(*below))) {
            return "below";
        }
    }
    return LayerEnabledAbove(create_info, [](std::string_view name) { return depthxr::IsFovCropLayerName(name); },
                             L"XR_APILAYER_MLEDOUR_fov_crop.dll")
               ? "above"
               : "absent";
}

RuntimeExtensionScan ScanRuntimeInstanceExtensions(const XrApiLayerNextInfo* next_info) {
    RuntimeExtensionScan scan;
    const PFN_xrGetInstanceProcAddr next_get_instance_proc_addr =
        next_info ? next_info->nextGetInstanceProcAddr : nullptr;
    if (!next_get_instance_proc_addr) {
        scan.detail = "next-get-instance-proc-addr-unavailable";
        return scan;
    }
    if (LayerBelowNeedsAnInstance(next_info)) {
        scan.detail = "layer-below-needs-an-instance"; // the layers-below line names it
        return scan;
    }

    PFN_xrVoidFunction function = nullptr;
    scan.result = next_get_instance_proc_addr(
        XR_NULL_HANDLE, "xrEnumerateInstanceExtensionProperties", &function);
    if (XR_FAILED(scan.result)) {
        scan.detail = "enumeration-function-query-failed";
        return scan;
    }
    if (!function) {
        scan.detail = "enumeration-function-unavailable";
        return scan;
    }

    const auto enumerate_extension_properties =
        reinterpret_cast<PFN_xrEnumerateInstanceExtensionProperties>(function);
    scan.ran = true;
    uint32_t extension_count = 0;
    scan.result = enumerate_extension_properties(nullptr, 0, &extension_count, nullptr);
    if (XR_FAILED(scan.result)) {
        scan.detail = "enumeration-count-query-failed";
        return scan;
    }
    if (extension_count == 0) {
        scan.count = extension_count;
        scan.complete = true;
        scan.detail = "complete";
        return scan;
    }

    std::vector<XrExtensionProperties> properties(extension_count);
    for (XrExtensionProperties& property : properties) {
        property = {XR_TYPE_EXTENSION_PROPERTIES};
    }
    scan.result = enumerate_extension_properties(nullptr, extension_count, &extension_count, properties.data());
    scan.count = extension_count;
    if (XR_FAILED(scan.result)) {
        scan.detail = "enumeration-list-query-failed";
        return scan;
    }

    scan.names.reserve(extension_count);
    for (const XrExtensionProperties& property : properties) {
        scan.names.emplace_back(property.extensionName);
    }
    scan.complete = true;
    scan.detail = "complete";
    return scan;
}

std::string ToLowerAscii(std::string value) {
    for (char& character : value) {
        character = static_cast<char>(std::tolower(static_cast<unsigned char>(character)));
    }
    return value;
}

// Path to the active OpenXR runtime manifest, honoring the loader's precedence:
// the XR_RUNTIME_JSON override, then the per-user then machine-wide registry entry.
// Returns empty when it cannot be resolved.
std::string ReadActiveOpenXrRuntimeManifestPath() {
    if (const char* env_path = std::getenv("XR_RUNTIME_JSON"); env_path && *env_path != '\0') {
        return env_path;
    }

    for (const HKEY root : {HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE}) {
        HKEY key = nullptr;
        if (RegOpenKeyExW(root, L"SOFTWARE\\Khronos\\OpenXR\\1", 0, KEY_READ, &key) != ERROR_SUCCESS) {
            continue;
        }

        wchar_t buffer[2048]{};
        DWORD size = sizeof(buffer);
        DWORD type = 0;
        const LONG result =
            RegQueryValueExW(key, L"ActiveRuntime", nullptr, &type, reinterpret_cast<LPBYTE>(buffer), &size);
        RegCloseKey(key);
        if (result != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ)) {
            continue;
        }

        int length = static_cast<int>(size / sizeof(wchar_t));
        while (length > 0 && buffer[length - 1] == L'\0') {
            --length;
        }
        if (length <= 0) {
            continue;
        }
        const int needed = WideCharToMultiByte(CP_UTF8, 0, buffer, length, nullptr, 0, nullptr, nullptr);
        if (needed <= 0) {
            continue;
        }
        std::string path(static_cast<size_t>(needed), '\0');
        WideCharToMultiByte(CP_UTF8, 0, buffer, length, path.data(), needed, nullptr, nullptr);
        if (!path.empty()) {
            return path;
        }
    }

    return {};
}

// Reliable Varjo detection: identify the active OpenXR runtime rather than probing
// extensions before instance creation (which proved unreliable on Varjo). Reads no
// OpenXR state, creates no instance, and is a pure no-op on non-Varjo runtimes.
bool ActiveOpenXrRuntimeIsVarjo(std::string& out_path) {
    out_path = ReadActiveOpenXrRuntimeManifestPath();
    if (out_path.empty()) {
        return false;
    }
    if (ToLowerAscii(out_path).find("varjo") != std::string::npos) {
        return true;
    }
    // Fall back to the manifest contents (its runtime name is "Varjo OpenXR Runtime")
    // in case the runtime is installed under a non-obvious path.
    std::ifstream file(out_path, std::ios::binary);
    if (file) {
        std::string content((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
        if (ToLowerAscii(std::move(content)).find("varjo") != std::string::npos) {
            return true;
        }
    }
    return false;
}

} // namespace
} // namespace depthxr

extern "C" {

static XrResult XRAPI_CALL LayerGetInstanceProcAddr(XrInstance instance, const char* name,
                                                    PFN_xrVoidFunction* function) {
    if (!function || !name) {
        return XR_ERROR_VALIDATION_FAILURE;
    }

    const std::string_view requested(name);
    // Without an instance OpenXR answers for three functions only. A layer
    // above may ask for them before it creates its instance: the chain below
    // answers (or there is none yet: OpenXrLayer::GetInstanceProcAddr). Any
    // other name is the handle's error, never one of the layer's functions.
    if (instance == XR_NULL_HANDLE && requested != "xrEnumerateInstanceExtensionProperties" &&
        requested != "xrEnumerateApiLayerProperties" && requested != "xrCreateInstance") {
        *function = nullptr;
        return XR_ERROR_HANDLE_INVALID;
    }
    // Track application gaze independently of VectorXR's Quadviews feature.
    if (requested == "xrCreateActionSet") {
        *function = reinterpret_cast<PFN_xrVoidFunction>(depthxr::DepthxrCreateActionSet);
        return XR_SUCCESS;
    }
    if (requested == "xrCreateAction") {
        *function = reinterpret_cast<PFN_xrVoidFunction>(depthxr::DepthxrCreateAction);
        return XR_SUCCESS;
    }
    if (requested == "xrDestroyAction") {
        *function = reinterpret_cast<PFN_xrVoidFunction>(depthxr::DepthxrDestroyAction);
        return XR_SUCCESS;
    }
    if (requested == "xrDestroyActionSet") {
        *function = reinterpret_cast<PFN_xrVoidFunction>(depthxr::DepthxrDestroyActionSet);
        return XR_SUCCESS;
    }
    if (requested == "xrSuggestInteractionProfileBindings") {
        *function = reinterpret_cast<PFN_xrVoidFunction>(depthxr::DepthxrSuggestInteractionProfileBindings);
        return XR_SUCCESS;
    }
    if (requested == "xrCreateActionSpace") {
        *function = reinterpret_cast<PFN_xrVoidFunction>(depthxr::DepthxrCreateActionSpace);
        return XR_SUCCESS;
    }
    if (requested == "xrGetInstanceProcAddr") {
        *function = reinterpret_cast<PFN_xrVoidFunction>(xrGetInstanceProcAddr);
        return XR_SUCCESS;
    }
    if (requested == "xrDestroyInstance") {
        *function = reinterpret_cast<PFN_xrVoidFunction>(depthxr::DepthxrDestroyInstance);
        return XR_SUCCESS;
    }
    if (requested == "xrCreateSession") {
        *function = reinterpret_cast<PFN_xrVoidFunction>(depthxr::DepthxrCreateSession);
        return XR_SUCCESS;
    }
    if (requested == "xrDestroySession") {
        *function = reinterpret_cast<PFN_xrVoidFunction>(depthxr::DepthxrDestroySession);
        return XR_SUCCESS;
    }
    if (requested == "xrBeginSession") {
        *function = reinterpret_cast<PFN_xrVoidFunction>(depthxr::DepthxrBeginSession);
        return XR_SUCCESS;
    }
    if (requested == "xrEndSession") {
        *function = reinterpret_cast<PFN_xrVoidFunction>(depthxr::DepthxrEndSession);
        return XR_SUCCESS;
    }
    if (requested == "xrAttachSessionActionSets") {
        *function = reinterpret_cast<PFN_xrVoidFunction>(depthxr::DepthxrAttachSessionActionSets);
        return XR_SUCCESS;
    }
    if (requested == "xrSyncActions") {
        *function = reinterpret_cast<PFN_xrVoidFunction>(depthxr::DepthxrSyncActions);
        return XR_SUCCESS;
    }
    if (requested == "xrWaitFrame") {
        *function = reinterpret_cast<PFN_xrVoidFunction>(depthxr::DepthxrWaitFrame);
        return XR_SUCCESS;
    }
    if (requested == "xrBeginFrame") {
        *function = reinterpret_cast<PFN_xrVoidFunction>(depthxr::DepthxrBeginFrame);
        return XR_SUCCESS;
    }
    if (requested == "xrEndFrame") {
        *function = reinterpret_cast<PFN_xrVoidFunction>(depthxr::DepthxrEndFrame);
        return XR_SUCCESS;
    }
    if (requested == "xrGetSystemProperties") {
        *function = reinterpret_cast<PFN_xrVoidFunction>(depthxr::DepthxrGetSystemProperties);
        return XR_SUCCESS;
    }
    if (requested == "xrEnumerateEnvironmentBlendModes") {
        *function = reinterpret_cast<PFN_xrVoidFunction>(depthxr::DepthxrEnumerateEnvironmentBlendModes);
        return XR_SUCCESS;
    }
    if (requested == "xrEnumerateViewConfigurations") {
        *function = reinterpret_cast<PFN_xrVoidFunction>(depthxr::DepthxrEnumerateViewConfigurations);
        return XR_SUCCESS;
    }
    if (requested == "xrGetViewConfigurationProperties") {
        *function = reinterpret_cast<PFN_xrVoidFunction>(depthxr::DepthxrGetViewConfigurationProperties);
        return XR_SUCCESS;
    }
    if (requested == "xrEnumerateViewConfigurationViews") {
        *function = reinterpret_cast<PFN_xrVoidFunction>(depthxr::DepthxrEnumerateViewConfigurationViews);
        return XR_SUCCESS;
    }
    // XR_KHR_visibility_mask's, where the chain below has it for the instance
    // (the extension enabled): otherwise the application gets the chain's
    // answer below, never a function of the layer's.
    if (requested == "xrGetVisibilityMaskKHR" && depthxr::OpenXrLayer::Instance().HasVisibilityMask()) {
        *function = reinterpret_cast<PFN_xrVoidFunction>(depthxr::DepthxrGetVisibilityMaskKHR);
        return XR_SUCCESS;
    }
    if (requested == "xrEnumerateSwapchainFormats") {
        *function = reinterpret_cast<PFN_xrVoidFunction>(depthxr::DepthxrEnumerateSwapchainFormats);
        return XR_SUCCESS;
    }
    if (requested == "xrCreateSwapchain") {
        *function = reinterpret_cast<PFN_xrVoidFunction>(depthxr::DepthxrCreateSwapchain);
        return XR_SUCCESS;
    }
    if (requested == "xrDestroySwapchain") {
        *function = reinterpret_cast<PFN_xrVoidFunction>(depthxr::DepthxrDestroySwapchain);
        return XR_SUCCESS;
    }
    if (requested == "xrEnumerateSwapchainImages") {
        *function = reinterpret_cast<PFN_xrVoidFunction>(depthxr::DepthxrEnumerateSwapchainImages);
        return XR_SUCCESS;
    }
    if (requested == "xrAcquireSwapchainImage") {
        *function = reinterpret_cast<PFN_xrVoidFunction>(depthxr::DepthxrAcquireSwapchainImage);
        return XR_SUCCESS;
    }
    if (requested == "xrWaitSwapchainImage") {
        *function = reinterpret_cast<PFN_xrVoidFunction>(depthxr::DepthxrWaitSwapchainImage);
        return XR_SUCCESS;
    }
    if (requested == "xrReleaseSwapchainImage") {
        *function = reinterpret_cast<PFN_xrVoidFunction>(depthxr::DepthxrReleaseSwapchainImage);
        return XR_SUCCESS;
    }
    if (requested == "xrEnumerateReferenceSpaces") {
        *function = reinterpret_cast<PFN_xrVoidFunction>(depthxr::DepthxrEnumerateReferenceSpaces);
        return XR_SUCCESS;
    }
    if (requested == "xrGetReferenceSpaceBoundsRect") {
        *function = reinterpret_cast<PFN_xrVoidFunction>(depthxr::DepthxrGetReferenceSpaceBoundsRect);
        return XR_SUCCESS;
    }
    if (requested == "xrCreateReferenceSpace") {
        *function = reinterpret_cast<PFN_xrVoidFunction>(depthxr::DepthxrCreateReferenceSpace);
        return XR_SUCCESS;
    }
    if (requested == "xrDestroySpace") {
        *function = reinterpret_cast<PFN_xrVoidFunction>(depthxr::DepthxrDestroySpace);
        return XR_SUCCESS;
    }
    if (requested == "xrLocateSpace") {
        *function = reinterpret_cast<PFN_xrVoidFunction>(depthxr::DepthxrLocateSpace);
        return XR_SUCCESS;
    }
    if (requested == "xrLocateSpaces" && depthxr::OpenXrLayer::Instance().HasLocateSpaces()) {
        *function = reinterpret_cast<PFN_xrVoidFunction>(depthxr::DepthxrLocateSpaces);
        return XR_SUCCESS;
    }
    if (requested == "xrLocateSpacesKHR" && depthxr::OpenXrLayer::Instance().HasLocateSpacesKhr()) {
        *function = reinterpret_cast<PFN_xrVoidFunction>(depthxr::DepthxrLocateSpacesKHR);
        return XR_SUCCESS;
    }
    if (requested == "xrPollEvent") {
        *function = reinterpret_cast<PFN_xrVoidFunction>(depthxr::DepthxrPollEvent);
        return XR_SUCCESS;
    }
    if (requested == "xrLocateViews") {
        *function = reinterpret_cast<PFN_xrVoidFunction>(depthxr::DepthxrLocateViews);
        return XR_SUCCESS;
    }
    // XR_KHR_vulkan_enable(2) for Frame Generation's Vulkan bridge, where the runtime offers them.
    if (const PFN_xrVoidFunction hook = depthxr::VulkanEnableHook(instance, name)) {
        *function = hook;
        return XR_SUCCESS;
    }

    depthxr::OpenXrLayer& layer = depthxr::OpenXrLayer::Instance();
    const XrResult result = layer.GetInstanceProcAddr(instance, name, function);
    if (XR_FAILED(result)) {
        *function = nullptr;
    }
    // The handshake census's own hooks, on functions the runtime has.
    if (layer.HandshakeCensusActive() && XR_SUCCEEDED(result) && *function) {
        depthxr::OpenXrLayer::CensusFunction slot{};
        if (const PFN_xrVoidFunction hook = depthxr::CensusHook(requested, slot)) {
            layer.SetCensusNext(slot, *function);
            *function = hook;
        }
    }
    return result;
}

XrResult XRAPI_CALL xrGetInstanceProcAddr(XrInstance instance, const char* name, PFN_xrVoidFunction* function) {
    // An instance VectorXR passes straight through: the functions below it,
    // but its xrDestroyInstance forgets it first (a handle can come back).
    depthxr::PassThroughInstance pass_through;
    if (instance != XR_NULL_HANDLE && name && function &&
        depthxr::FindPassThroughInstance(instance, &pass_through)) {
        const std::string_view requested(name);
        if (requested == "xrDestroyInstance") {
            *function = reinterpret_cast<PFN_xrVoidFunction>(depthxr::PassThroughDestroyInstance);
            return XR_SUCCESS;
        }
        if (requested == "xrGetInstanceProcAddr") {
            *function = reinterpret_cast<PFN_xrVoidFunction>(xrGetInstanceProcAddr);
            return XR_SUCCESS;
        }
        return pass_through.next_get_instance_proc_addr(instance, name, function);
    }
    const XrResult result = LayerGetInstanceProcAddr(instance, name, function);
    depthxr::OpenXrLayer& layer = depthxr::OpenXrLayer::Instance();
    if (layer.HandshakeCensusActive() && name) {
        layer.CensusProcAddr(name, result, XR_SUCCEEDED(result) && function && *function);
    }
    return result;
}

XrResult XRAPI_CALL xrCreateApiLayerInstance(const XrInstanceCreateInfo* instance_create_info,
                                             const depthxr::XrApiLayerCreateInfo* layer_info,
                                             XrInstance* instance) {
    using namespace depthxr;

    if (!instance_create_info || !layer_info || !instance || !layer_info->nextInfo) {
        return XR_ERROR_INITIALIZATION_FAILED;
    }

    if (layer_info->structType != XR_LOADER_INTERFACE_STRUCT_API_LAYER_CREATE_INFO ||
        layer_info->structVersion != XR_API_LAYER_CREATE_INFO_STRUCT_VERSION ||
        layer_info->structSize < sizeof(XrApiLayerCreateInfo)) {
        return XR_ERROR_INITIALIZATION_FAILED;
    }

    XrApiLayerNextInfo* next_info = layer_info->nextInfo;
    if (next_info->structType != XR_LOADER_INTERFACE_STRUCT_API_LAYER_NEXT_INFO ||
        next_info->structVersion != XR_API_LAYER_NEXT_INFO_STRUCT_VERSION ||
        next_info->structSize < sizeof(XrApiLayerNextInfo) || !next_info->nextGetInstanceProcAddr ||
        !next_info->nextCreateApiLayerInstance) {
        return XR_ERROR_INITIALIZATION_FAILED;
    }

    const std::string application_name(
        instance_create_info->applicationInfo.applicationName,
        strnlen(instance_create_info->applicationInfo.applicationName, XR_MAX_APPLICATION_NAME_SIZE));
    if (OpenXrLayer::RetiredInstance retired;
        !OpenXrLayer::Instance().CanCreateInstance() &&
        OpenXrLayer::Instance().RetireIdleInstance(
            application_name, &retired, [&](const OpenXrLayer::RetiredInstance& info) {
                // Register pass-through before EndInstance drops the active instance so
                // concurrent lookups on the retired handle never observe a gap.
                PassThroughInstance pass_through;
                pass_through.next_get_instance_proc_addr = info.next_get_instance_proc_addr;
                pass_through.next_destroy_instance = info.next_destroy_instance;
                RememberPassThroughInstance(info.instance, pass_through);
            })) {
        // Retired probe instance now passes through; this instance becomes VectorXR's.
    }
    if (!OpenXrLayer::Instance().CanCreateInstance()) {
        // A second instance while VectorXR's can have a session: straight
        // through, untouched.
        XrApiLayerCreateInfo pass_through_info = *layer_info;
        pass_through_info.nextInfo = next_info->next;
        const XrResult result =
            next_info->nextCreateApiLayerInstance(instance_create_info, &pass_through_info, instance);
        if (XR_SUCCEEDED(result)) {
            PassThroughInstance pass_through;
            pass_through.next_get_instance_proc_addr = next_info->nextGetInstanceProcAddr;
            PFN_xrVoidFunction destroy = nullptr;
            if (XR_SUCCEEDED(next_info->nextGetInstanceProcAddr(*instance, "xrDestroyInstance", &destroy))) {
                pass_through.next_destroy_instance = reinterpret_cast<PFN_xrDestroyInstance>(destroy);
            }
            RememberPassThroughInstance(*instance, pass_through);
        }
        OpenXrLayer::Instance().NotePassThroughInstance(application_name, result);
        return result;
    }

    XrApiLayerCreateInfo chain_info = *layer_info;
    chain_info.nextInfo = next_info->next;

    OpenXrLayer::InstanceCreateDiagnostics diagnostics;
    // The API layers between VectorXR and the runtime see what VectorXR sends
    // on (a bridged Direct3D 11 game's session is Direct3D 12 for them). The
    // first entry is VectorXR's own.
    for (const XrApiLayerNextInfo* below = next_info->next; below; below = below->next) {
        if (!diagnostics.layers_below.empty()) {
            diagnostics.layers_below += ' ';
        }
        diagnostics.layers_below += std::string(below->layerName, strnlen(below->layerName, XR_MAX_API_LAYER_NAME_SIZE));
    }
    diagnostics.openxr_toolkit = OpenXrToolkitPosition(*instance_create_info, next_info);
    diagnostics.quad_views_foveated = QuadViewsFoveatedPosition(instance_create_info, next_info);
    diagnostics.fov_crop_layer = FovCropLayerPosition(instance_create_info, next_info);
    diagnostics.cheeky_layer = CheekyFoveatedDlssLayerPosition(next_info);
    diagnostics.ofxr_bridge_layer = OfxrBridgeLayerPosition(instance_create_info, next_info, diagnostics.ofxr_bridge_name);
    diagnostics.cheeky_modules = CheekyFoveatedDlssModules();
    constexpr const char* d3d11_extension = "XR_KHR_D3D11_enable";
    constexpr const char* d3d12_extension = "XR_KHR_D3D12_enable";
    diagnostics.app_requested_d3d11 = ApplicationRequestedExtension(instance_create_info, d3d11_extension);
    const bool app_requested_d3d12 = ApplicationRequestedExtension(instance_create_info, d3d12_extension);
    const bool app_requested_vulkan =
        ApplicationRequestedExtension(instance_create_info, "XR_KHR_vulkan_enable") ||
        ApplicationRequestedExtension(instance_create_info, "XR_KHR_vulkan_enable2");
    // Decide from the application's extensions, before a Frame Generation
    // bridge can add D3D12. A Vulkan-only instance needs a native provider.
    const bool direct3d = diagnostics.app_requested_d3d11 || app_requested_d3d12;
    const bool native_only = app_requested_vulkan && !direct3d;
    diagnostics.app_requested_quad_views =
        ApplicationRequestedExtension(instance_create_info, XR_VARJO_QUAD_VIEWS_EXTENSION_NAME);
    diagnostics.app_requested_varjo_foveated_rendering =
        ApplicationRequestedExtension(instance_create_info, XR_VARJO_FOVEATED_RENDERING_EXTENSION_NAME);
    diagnostics.app_requested_eye_gaze =
        ApplicationRequestedExtension(instance_create_info, XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME);

    // Native Varjo extensions are part of the app/runtime contract, not a VectorXR
    // feature toggle. Always preserve them for the active Varjo runtime. VectorXR's
    // profile still decides whether scaling/sharpening modifications are applied,
    // but disabling Quadviews must never disable an application's native path.
    const bool app_requested_layer_owned_quadviews =
        !native_only &&
        (diagnostics.app_requested_quad_views || diagnostics.app_requested_varjo_foveated_rendering);
    const bool app_uses_openxr_1_1 =
        instance_create_info->applicationInfo.apiVersion >= XR_MAKE_VERSION(1, 1, 0);
    const bool app_can_use_core_foveated_inset =
        app_uses_openxr_1_1 && direct3d &&
        OpenXrLayer::Instance().IsVarjoCompatibleQuadviewsEligible();
    const bool consider_quadviews_eye_gaze =
        app_requested_layer_owned_quadviews || app_can_use_core_foveated_inset;
    RuntimeExtensionScan extension_scan;
    bool forward_varjo_quad_views = native_only && diagnostics.app_requested_quad_views;
    bool forward_varjo_foveated = native_only && diagnostics.app_requested_varjo_foveated_rendering;
    bool speculative_varjo_quad_extensions = false;
    bool suite_enabled = true;
    if (consider_quadviews_eye_gaze) {
        diagnostics.varjo_compatible_eligible = OpenXrLayer::Instance().IsVarjoCompatibleQuadviewsEligible();
        suite_enabled = OpenXrLayer::Instance().IsSuiteEnabled();

        // Always scan (even when ineligible) so the logs show exactly what the
        // pre-instance probe returned — this is the signal the forward hinges on.
        extension_scan = ScanRuntimeInstanceExtensions(next_info);
        diagnostics.pre_instance_extension_scan_ran = extension_scan.ran;
        diagnostics.pre_instance_extension_scan_complete = extension_scan.complete;
        diagnostics.pre_instance_extension_scan_detail = extension_scan.detail;
        diagnostics.pre_instance_extension_scan_result = extension_scan.result;
        diagnostics.pre_instance_extension_count = extension_scan.count;
        diagnostics.runtime_advertises_varjo_quad =
            extension_scan.Contains(XR_VARJO_QUAD_VIEWS_EXTENSION_NAME);
        diagnostics.runtime_advertises_varjo_foveated =
            extension_scan.Contains(XR_VARJO_FOVEATED_RENDERING_EXTENSION_NAME);
        std::string joined_extensions;
        for (const std::string& name : extension_scan.names) {
            if (!joined_extensions.empty()) {
                joined_extensions += ' ';
            }
            joined_extensions += name;
        }
        diagnostics.pre_instance_extensions = std::move(joined_extensions);

        std::string active_runtime_path;
        diagnostics.active_runtime_is_varjo = ActiveOpenXrRuntimeIsVarjo(active_runtime_path);
        diagnostics.active_runtime_path = std::move(active_runtime_path);

        if (app_requested_layer_owned_quadviews) {
            // The manifest identity is a fallback for Varjo, whose pre-instance
            // extension probe can return false negatives. When the pre-instance
            // probe could not complete (for example because a layer below such as
            // OBS Mirror or OpenXR Toolkit requires an instance first), treat
            // support as unknown rather than absent: pass requested XR_VARJO_*
            // extensions through verbatim and strip them only if the runtime
            // refuses them on retry.
            if (diagnostics.active_runtime_is_varjo) {
                forward_varjo_quad_views = diagnostics.app_requested_quad_views;
                forward_varjo_foveated = diagnostics.app_requested_varjo_foveated_rendering;
            } else if (!extension_scan.complete) {
                forward_varjo_quad_views = diagnostics.app_requested_quad_views;
                forward_varjo_foveated = diagnostics.app_requested_varjo_foveated_rendering;
                speculative_varjo_quad_extensions = forward_varjo_quad_views || forward_varjo_foveated;
            } else {
                forward_varjo_quad_views =
                    diagnostics.app_requested_quad_views && diagnostics.runtime_advertises_varjo_quad;
                forward_varjo_foveated =
                    diagnostics.app_requested_varjo_foveated_rendering && diagnostics.runtime_advertises_varjo_foveated;
            }
        }
    }
    // Pimax OpenXR offers foveated rendering on a stereo-only runtime. Preserve
    // that extension, but when the game requested quad views it is the quad
    // extension that decides who supplies them and whether we need eye gaze.
    const auto uses_native_quadviews = [&](bool quad, bool foveated) {
        return diagnostics.app_requested_quad_views ? quad : foveated;
    };
    diagnostics.varjo_compatible_quad_forwarded =
        uses_native_quadviews(forward_varjo_quad_views, forward_varjo_foveated);

    // The space-warp probe (spacewarp_probe.h): its manifests advertise the
    // extensions on a runtime without them, so the layer keeps them from such
    // a runtime. One the runtime lists goes on as it is. A manifest loads the
    // layer while VECTORXR_SPACEWARP_PROBE is set, whatever its value, so any
    // value takes them over (one other than fb, ext or both is warned about).
    diagnostics.spacewarp_probe_value = ReadSpaceWarpProbeVariable();
    diagnostics.spacewarp_probe = SpaceWarpProbeName(ParseSpaceWarpProbe(diagnostics.spacewarp_probe_value.c_str()));
    diagnostics.app_requested_fb_space_warp =
        ApplicationRequestedExtension(instance_create_info, XR_FB_SPACE_WARP_EXTENSION_NAME);
    diagnostics.app_requested_frame_synthesis =
        ApplicationRequestedExtension(instance_create_info, XR_EXT_FRAME_SYNTHESIS_EXTENSION_NAME);
    // The probe's look at the runtime's list, which its handshake census
    // (handshake_census.h) logs too: taken whenever the variable is set.
    RuntimeExtensionScan probe_scan;
    if (!diagnostics.spacewarp_probe_value.empty()) {
        probe_scan = extension_scan.ran ? extension_scan : ScanRuntimeInstanceExtensions(next_info);
    }
    if (!diagnostics.spacewarp_probe_value.empty() &&
        (diagnostics.app_requested_fb_space_warp || diagnostics.app_requested_frame_synthesis)) {
        const RuntimeExtensionScan& spacewarp_scan = probe_scan;
        diagnostics.spacewarp_scan_complete = spacewarp_scan.complete;
        diagnostics.runtime_lists_fb_space_warp = spacewarp_scan.Contains(XR_FB_SPACE_WARP_EXTENSION_NAME);
        diagnostics.runtime_lists_frame_synthesis = spacewarp_scan.Contains(XR_EXT_FRAME_SYNTHESIS_EXTENSION_NAME);
        diagnostics.fb_space_warp_owned = SpaceWarpProbeOwns(
            true, diagnostics.app_requested_fb_space_warp, diagnostics.runtime_lists_fb_space_warp);
        diagnostics.frame_synthesis_owned = SpaceWarpProbeOwns(
            true, diagnostics.app_requested_frame_synthesis, diagnostics.runtime_lists_frame_synthesis);
    }

    std::vector<const char*> base_downstream_extensions;
    base_downstream_extensions.reserve(instance_create_info->enabledExtensionCount + 1);
    for (uint32_t i = 0; i < instance_create_info->enabledExtensionCount; ++i) {
        const char* extension_name = instance_create_info->enabledExtensionNames[i];
        if (!extension_name) {
            continue;
        }
        // Keep each layer-owned Varjo extension independently when forwarding
        // it for native/downstream quad views; otherwise strip as usual.
        if (std::string_view(extension_name) == XR_VARJO_QUAD_VIEWS_EXTENSION_NAME && !forward_varjo_quad_views) {
            continue;
        }
        if (std::string_view(extension_name) == XR_VARJO_FOVEATED_RENDERING_EXTENSION_NAME &&
            !forward_varjo_foveated) {
            continue;
        }
        if ((diagnostics.fb_space_warp_owned && std::string_view(extension_name) == XR_FB_SPACE_WARP_EXTENSION_NAME) ||
            (diagnostics.frame_synthesis_owned &&
             std::string_view(extension_name) == XR_EXT_FRAME_SYNTHESIS_EXTENSION_NAME)) {
            continue;
        }
        base_downstream_extensions.push_back(extension_name);
    }

    if (consider_quadviews_eye_gaze) {
        diagnostics.eye_gaze_probe_state = ClassifyEyeGazeProbe(
            extension_scan.complete,
            extension_scan.Contains(XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME));

        std::vector<std::string_view> advertised_extensions;
        advertised_extensions.reserve(extension_scan.names.size());
        for (const std::string& extension_name : extension_scan.names) {
            advertised_extensions.emplace_back(extension_name);
        }

        std::vector<std::string_view> corroborating_forwarded_extensions;
        corroborating_forwarded_extensions.reserve(base_downstream_extensions.size());
        for (const char* extension_name : base_downstream_extensions) {
            if (!extension_name ||
                std::string_view(extension_name) == XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME) {
                continue;
            }
            corroborating_forwarded_extensions.emplace_back(extension_name);
            if (extension_scan.complete && !extension_scan.Contains(extension_name)) {
                if (!diagnostics.pre_instance_missing_forwarded_extensions.empty()) {
                    diagnostics.pre_instance_missing_forwarded_extensions += ' ';
                }
                diagnostics.pre_instance_missing_forwarded_extensions += extension_name;
                ++diagnostics.pre_instance_missing_forwarded_extension_count;
            }
        }

        diagnostics.eye_gaze_probe_structurally_unreliable =
            diagnostics.eye_gaze_probe_state == EyeGazeProbeState::kAbsent &&
            IsRuntimeExtensionProbeStructurallyUnreliable(
                extension_scan.complete,
                advertised_extensions,
                corroborating_forwarded_extensions);
    }

    std::vector<const char*> first_downstream_extensions = base_downstream_extensions;
    // Frame Generation runs a Direct3D 11 or Vulkan game on a Direct3D 12
    // session (the Direct3D 11 and Vulkan bridges), which needs
    // XR_KHR_D3D12_enable from the start. It is added only while Frame
    // Generation is enabled for this executable (and the game's API's bridge
    // is not switched off) and the runtime offers it (or its pre-instance
    // list cannot be trusted: such scans sometimes come back empty), ahead of
    // the layer's other additions, and it never makes the application's
    // instance fail (see the retry below).
    diagnostics.vulkan_enable1_requested = ApplicationRequestedExtension(instance_create_info, "XR_KHR_vulkan_enable");
    diagnostics.vulkan_enable_version =
        ApplicationRequestedExtension(instance_create_info, "XR_KHR_vulkan_enable2") ? 2
        : diagnostics.vulkan_enable1_requested                                          ? 1
                                                                                        : 0;
    // Quad-Views-Foveated works on more applications from 2.0. Below VectorXR
    // it changes a stereo application's views only through its field-of-view
    // override.
    if (diagnostics.quad_views_foveated != "absent") {
        try {
            const HMODULE module = QuadViewsFoveatedModule();
            diagnostics.quad_views_foveated_major = ModuleMajorVersion(module);
            diagnostics.quad_views_foveated_works =
                QuadViewsFoveatedWorksOn(diagnostics.quad_views_foveated_major, diagnostics.app_requested_d3d11,
                                         app_requested_d3d12 || diagnostics.vulkan_enable_version != 0);
            if (diagnostics.quad_views_foveated == "below" && diagnostics.quad_views_foveated_works) {
                diagnostics.quad_views_foveated_fov_override = QuadViewsFoveatedMayOverrideFov(module);
            }
        } catch (...) {
            diagnostics.quad_views_foveated_works = true;
            diagnostics.quad_views_foveated_fov_override = true;
        }
    }
    // The application's graphics extension, of an API a bridge takes.
    const char* const bridged_extension = diagnostics.app_requested_d3d11              ? d3d11_extension
                                          : diagnostics.vulkan_enable_version == 2 ? "XR_KHR_vulkan_enable2"
                                          : diagnostics.vulkan_enable_version == 1 ? "XR_KHR_vulkan_enable"
                                                                                   : nullptr;
    const char* const app_graphics_extension =
        bridged_extension ? bridged_extension : (app_requested_d3d12 ? d3d12_extension : nullptr);
    RuntimeExtensionScan d3d12_scan;
    if (bridged_extension && !ExtensionListContains(first_downstream_extensions, d3d12_extension) &&
        (diagnostics.app_requested_d3d11 ? OpenXrLayer::Instance().WantsD3D11Bridge()
                                         : OpenXrLayer::Instance().WantsVulkanBridge())) {
        diagnostics.d3d12_wanted = true;
        d3d12_scan = extension_scan.ran ? extension_scan : ScanRuntimeInstanceExtensions(next_info);
        // A scan is trusted when it lists the extension the application enabled.
        diagnostics.d3d12_scan_trusted = d3d12_scan.complete && d3d12_scan.Contains(bridged_extension);
        if (!diagnostics.d3d12_scan_trusted || d3d12_scan.Contains(d3d12_extension)) {
            first_downstream_extensions.push_back(d3d12_extension);
            diagnostics.layer_injected_d3d12 = true;
        }
    }
    diagnostics.eye_gaze_probe_known_unreliable =
        IsEyeGazeExtensionProbeKnownUnreliable(diagnostics.active_runtime_path);
    const EyeGazeRequestDecision eye_gaze_request = DecideEyeGazeExtensionRequest({
        consider_quadviews_eye_gaze,
        diagnostics.varjo_compatible_quad_forwarded,
        ExtensionListContains(first_downstream_extensions, XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME),
        diagnostics.eye_gaze_probe_state,
        diagnostics.eye_gaze_probe_structurally_unreliable,
        diagnostics.eye_gaze_probe_known_unreliable,
        suite_enabled,
    });
    diagnostics.eye_gaze_request_reason = eye_gaze_request.reason;
    diagnostics.layer_injected_eye_gaze_request = eye_gaze_request.inject_extension;
    if (diagnostics.layer_injected_eye_gaze_request) {
        first_downstream_extensions.push_back(XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME);
    }
    constexpr const char* turbo_clock_extension = "XR_KHR_win32_convert_performance_counter_time";
    bool injected_turbo_clock = false;
    RuntimeExtensionScan clock_scan;
    if (OpenXrLayer::Instance().WantsTurboClockConversion() &&
        !ExtensionListContains(first_downstream_extensions, turbo_clock_extension)) {
        clock_scan = extension_scan.ran ? extension_scan
                   : d3d12_scan.ran     ? d3d12_scan
                                        : ScanRuntimeInstanceExtensions(next_info);
        if (!clock_scan.complete || clock_scan.Contains(turbo_clock_extension)) {
            first_downstream_extensions.push_back(turbo_clock_extension);
            injected_turbo_clock = true;
        }
    }
    diagnostics.first_downstream_extension_count = static_cast<uint32_t>(first_downstream_extensions.size());

    XrInstanceCreateInfo downstream_create_info = *instance_create_info;
    downstream_create_info.enabledExtensionCount = static_cast<uint32_t>(first_downstream_extensions.size());
    downstream_create_info.enabledExtensionNames =
        first_downstream_extensions.empty() ? nullptr : first_downstream_extensions.data();

    XrResult result = next_info->nextCreateApiLayerInstance(&downstream_create_info, &chain_info, instance);
    diagnostics.first_create_result = result;

    // The layer's own additions are optional: a runtime refusing one of them
    // (XR_KHR_D3D12_enable, an eye-gaze extension its probe hid, or the
    // experimental clock it misadvertised) gets the instance without that one
    // alone, and the others are kept. Only when no single one explains the
    // refusal is the instance created with the application's own list.
    const auto refused_extension = [](XrResult attempt) {
        return attempt == XR_ERROR_EXTENSION_NOT_PRESENT || attempt == XR_ERROR_EXTENSION_DEPENDENCY_NOT_ENABLED;
    };
    const std::vector<const char*>* successful_downstream_extensions = &first_downstream_extensions;
    std::vector<std::vector<const char*>> retries;
    EyeGazeRequestDecision fallback_eye_gaze_request = eye_gaze_request;
    bool retry_injected_eye_gaze = false;
    if (refused_extension(result)) {
        // If a complete, trusted pre-instance scan already proved that an
        // app-required extension is missing from the runtime, removing
        // VectorXR's optional additions cannot succeed and retrying
        // nextCreateApiLayerInstance risks calling into a lower layer DLL that
        // unloaded on create failure (2.28). Require a non-empty scan that
        // corroborates the application's graphics extension so unreliable empty
        // runtime scans still allow optional-addition retries.
        const RuntimeExtensionScan& retry_scan =
            extension_scan.complete ? extension_scan : (d3d12_scan.complete ? d3d12_scan : clock_scan);
        const bool retry_scan_trusted =
            retry_scan.complete && !retry_scan.names.empty() &&
            (!app_graphics_extension || retry_scan.Contains(app_graphics_extension));
        bool app_extension_known_missing = false;
        if (retry_scan_trusted) {
            for (uint32_t i = 0; i < instance_create_info->enabledExtensionCount; ++i) {
                const char* extension_name = instance_create_info->enabledExtensionNames[i];
                if (!extension_name) {
                    continue;
                }
                if (speculative_varjo_quad_extensions && IsLayerOwnedExtension(extension_name)) {
                    continue;
                }
                if (!ExtensionListContains(first_downstream_extensions, extension_name)) {
                    continue;
                }
                if (!retry_scan.Contains(extension_name)) {
                    app_extension_known_missing = true;
                    break;
                }
            }
        }
        std::vector<const char*> additions;
        if (diagnostics.layer_injected_d3d12) {
            additions.push_back(d3d12_extension);
        }
        if (diagnostics.layer_injected_eye_gaze_request) {
            additions.push_back(XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME);
        }
        if (injected_turbo_clock) {
            additions.push_back(turbo_clock_extension);
        }
        if (!app_extension_known_missing) {
            retries = InstanceExtensionRetries(first_downstream_extensions, additions);
        }
        if (!app_extension_known_missing && speculative_varjo_quad_extensions) {
            if (forward_varjo_quad_views && forward_varjo_foveated) {
                // If the runtime supports XR_VARJO_quad_views without
                // XR_VARJO_foveated_rendering, keep XR_VARJO_quad_views before
                // falling back to stripping both.
                std::vector<const char*> without_foveated;
                without_foveated.reserve(first_downstream_extensions.size());
                for (const char* extension_name : first_downstream_extensions) {
                    if (extension_name &&
                        std::string_view(extension_name) == XR_VARJO_FOVEATED_RENDERING_EXTENSION_NAME) {
                        continue;
                    }
                    without_foveated.push_back(extension_name);
                }
                retries.push_back(without_foveated);
                std::vector<std::vector<const char*>> quad_only_retries =
                    InstanceExtensionRetries(without_foveated, additions);
                retries.insert(retries.end(), std::make_move_iterator(quad_only_retries.begin()),
                               std::make_move_iterator(quad_only_retries.end()));
            }
            // The runtime (or a layer below) may not support XR_VARJO_* even
            // though pre-instance probing was skipped. Retry with those
            // layer-owned extensions stripped while keeping layer additions.
            std::vector<const char*> without_varjo;
            without_varjo.reserve(first_downstream_extensions.size() + 1);
            for (const char* extension_name : first_downstream_extensions) {
                if (IsLayerOwnedExtension(extension_name)) {
                    continue;
                }
                without_varjo.push_back(extension_name);
            }
            std::vector<const char*> without_varjo_additions = additions;
            fallback_eye_gaze_request = DecideEyeGazeExtensionRequest({
                consider_quadviews_eye_gaze,
                false,
                ExtensionListContains(without_varjo, XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME),
                diagnostics.eye_gaze_probe_state,
                diagnostics.eye_gaze_probe_structurally_unreliable,
                diagnostics.eye_gaze_probe_known_unreliable,
                suite_enabled,
            });
            if (fallback_eye_gaze_request.inject_extension &&
                !ExtensionListContains(without_varjo, XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME)) {
                without_varjo.push_back(XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME);
                without_varjo_additions.push_back(XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME);
                retry_injected_eye_gaze = true;
            }
            retries.push_back(without_varjo);
            std::vector<std::vector<const char*>> stripped_retries =
                InstanceExtensionRetries(without_varjo, without_varjo_additions);
            retries.insert(retries.end(), std::make_move_iterator(stripped_retries.begin()),
                           std::make_move_iterator(stripped_retries.end()));
        }
    }
    for (const std::vector<const char*>& retry : retries) {
        *instance = XR_NULL_HANDLE;
        chain_info = *layer_info;
        chain_info.nextInfo = next_info->next;
        downstream_create_info.enabledExtensionCount = static_cast<uint32_t>(retry.size());
        downstream_create_info.enabledExtensionNames = retry.empty() ? nullptr : retry.data();
        result = next_info->nextCreateApiLayerInstance(&downstream_create_info, &chain_info, instance);
        successful_downstream_extensions = &retry;
        if (!refused_extension(result)) {
            break;
        }
    }
    if (!retries.empty()) {
        if (speculative_varjo_quad_extensions) {
            diagnostics.varjo_compatible_quad_forwarded = uses_native_quadviews(
                ExtensionListContains(*successful_downstream_extensions, XR_VARJO_QUAD_VIEWS_EXTENSION_NAME),
                ExtensionListContains(*successful_downstream_extensions, XR_VARJO_FOVEATED_RENDERING_EXTENSION_NAME));
            if (!diagnostics.varjo_compatible_quad_forwarded && retry_injected_eye_gaze) {
                diagnostics.eye_gaze_request_reason = fallback_eye_gaze_request.reason;
                diagnostics.layer_injected_eye_gaze_request = true;
            }
        }
        if (diagnostics.layer_injected_d3d12 &&
            !ExtensionListContains(*successful_downstream_extensions, d3d12_extension)) {
            diagnostics.retried_without_d3d12 = true;
            diagnostics.d3d12_retry_result = result;
            diagnostics.d3d12_refused_alone =
                successful_downstream_extensions->size() + 1 == first_downstream_extensions.size();
        }
        if (diagnostics.layer_injected_eye_gaze_request &&
            !ExtensionListContains(*successful_downstream_extensions, XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME)) {
            diagnostics.retried_without_eye_gaze = true;
            diagnostics.retry_create_result = result;
        }
    }

    if (XR_FAILED(result)) {
        return result;
    }

    diagnostics.d3d12_enabled = ExtensionListContains(*successful_downstream_extensions, d3d12_extension);
    diagnostics.final_downstream_extension_count =
        static_cast<uint32_t>(successful_downstream_extensions->size());
    const bool eye_gaze_extension_enabled = ExtensionListContains(
        *successful_downstream_extensions, XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME);

    diagnostics.turbo_clock_enabled =
        ExtensionListContains(*successful_downstream_extensions, turbo_clock_extension);
    if (!diagnostics.spacewarp_probe_value.empty()) {
        std::vector<std::string> requested;
        for (uint32_t i = 0; instance_create_info->enabledExtensionNames && i < instance_create_info->enabledExtensionCount;
             ++i) {
            if (instance_create_info->enabledExtensionNames[i]) {
                requested.emplace_back(instance_create_info->enabledExtensionNames[i]);
            }
        }
        std::vector<std::string> sent(successful_downstream_extensions->begin(),
                                      successful_downstream_extensions->end());
        diagnostics.handshake_census.push_back("xrCreateInstance: " + DescribeInstanceRequest(*instance_create_info) +
                                               " layersBelow=[" + diagnostics.layers_below +
                                               "] createResult=" + CensusResult(result) + " (first " +
                                               CensusResult(diagnostics.first_create_result) + ")");
        diagnostics.handshake_census.push_back(
            "xrCreateInstance extensions: " +
            DescribeInstanceExtensions(requested, probe_scan.complete, probe_scan.detail, probe_scan.names, sent));
    }
    // A handle a pass-through instance had (destroyed some other way) is
    // this instance's now.
    ForgetPassThroughInstance(*instance);
    // The runtime's instance exists from here. An exception must never leave
    // the layer (the loader turns it into a failure, or the game ends), and a
    // failure must not keep the instance: the runtime's is destroyed and the
    // layer forgets it, so the application can try again.
    XrResult created = XR_ERROR_RUNTIME_FAILURE;
    try {
        created = OpenXrLayer::Instance().OnInstanceCreated(
            instance_create_info, *instance, next_info->nextGetInstanceProcAddr, eye_gaze_extension_enabled,
            diagnostics);
    } catch (...) {
        created = XR_ERROR_RUNTIME_FAILURE;
    }
    if (XR_FAILED(created)) {
        OpenXrLayer::Instance().AbandonInstance();
        PFN_xrDestroyInstance next_destroy_instance = nullptr;
        if (XR_SUCCEEDED(next_info->nextGetInstanceProcAddr(
                *instance, "xrDestroyInstance", reinterpret_cast<PFN_xrVoidFunction*>(&next_destroy_instance))) &&
            next_destroy_instance) {
            next_destroy_instance(*instance);
        }
        *instance = XR_NULL_HANDLE;
    }
    return created;
}

XrResult __declspec(dllexport) XRAPI_CALL
    xrNegotiateLoaderApiLayerInterface(const depthxr::XrNegotiateLoaderInfo* loader_info,
                                       const char* api_layer_name,
                                       depthxr::XrNegotiateApiLayerRequest* api_layer_request) {
    using namespace depthxr;

    // Into the layer's own runtime: the game's crash reporting still sees the layer's fatal runtime errors.
    InstallCrtFailureReporting();
    OpenXrLayer::Instance().SetLayerDirectory(GetModuleDirectory());

    if (!loader_info || !api_layer_request || (api_layer_name && std::string_view(api_layer_name) != kLayerName)) {
        return XR_ERROR_INITIALIZATION_FAILED;
    }

    if (loader_info->structType != XR_LOADER_INTERFACE_STRUCT_LOADER_INFO ||
        loader_info->structVersion != XR_LOADER_INFO_STRUCT_VERSION ||
        loader_info->structSize < sizeof(XrNegotiateLoaderInfo) ||
        api_layer_request->structType != XR_LOADER_INTERFACE_STRUCT_API_LAYER_REQUEST ||
        api_layer_request->structVersion != XR_API_LAYER_INFO_STRUCT_VERSION ||
        api_layer_request->structSize < sizeof(XrNegotiateApiLayerRequest) ||
        loader_info->minInterfaceVersion > XR_CURRENT_LOADER_API_LAYER_VERSION ||
        loader_info->maxInterfaceVersion < XR_CURRENT_LOADER_API_LAYER_VERSION) {
        return XR_ERROR_INITIALIZATION_FAILED;
    }

    api_layer_request->layerInterfaceVersion = XR_CURRENT_LOADER_API_LAYER_VERSION;
    api_layer_request->layerApiVersion = XR_CURRENT_API_VERSION;
    api_layer_request->getInstanceProcAddr = xrGetInstanceProcAddr;
    api_layer_request->createApiLayerInstance = xrCreateApiLayerInstance;
    return XR_SUCCESS;
}

}
