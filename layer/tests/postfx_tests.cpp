// Sharpening & Color (image_postfx.h, submitted_image.h: Process and
// LayerSwapchainTarget). No argument: the CPU half (the settings' numbers,
// neutral detection, the shader constants, the reference math, the layer-owned
// target against a stand-in runtime). `d3d11` and `d3d12`: the pass on the
// software adapter (WARP), never a hardware one, against the CPU reference.

#include <windows.h>
#include <d3d11_1.h>
#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>
#include <wrl/client.h>
#include <openxr/openxr_platform.h>

#include "depthxr/image_postfx.h"
#include "depthxr/submitted_image.h"
#include "test_d3d11_predicate.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <iostream>
#include <map>
#include <string>
#include <thread>
#include <vector>

using namespace depthxr;
using Microsoft::WRL::ComPtr;

namespace {

int checks = 0;

void Expect(bool ok, const std::string& why) {
    ++checks;
    if (!ok) {
        std::cerr << "FAILED: " << why << '\n';
        std::exit(1);
    }
}

bool Close(float a, float b, float tolerance = 1e-5f) {
    return std::fabs(a - b) <= tolerance;
}

// ---- CPU ----

void TestConstants() {
    ImageSettings settings;
    PostFxConstants neutral = MakePostFxConstants(settings);
    Expect(neutral.sharpness == 0.0f && neutral.brightness == 0.0f && neutral.contrast == 1.0f &&
               neutral.saturation == 1.0f && neutral.gain[0] == 1.0f && neutral.gain[1] == 1.0f &&
               neutral.gain[2] == 1.0f,
           "The default settings are the neutral constants");
    Expect(PostFxIsNeutral(neutral) && !PostFxHasColor(neutral) && !PostFxHasSharpening(neutral) &&
               ImageSettingsAreNeutral(settings),
           "The default settings are neutral");

    settings.sharpness = 100.0;
    settings.brightness = 100.0;
    settings.contrast = 100.0;
    settings.saturation = 100.0;
    settings.gain_red = 100.0;
    settings.gain_green = 0.0;
    settings.gain_blue = 75.0;
    PostFxConstants high = MakePostFxConstants(settings);
    Expect(Close(high.sharpness, 1.0f) && Close(high.brightness, 0.25f) && Close(high.contrast, 2.0f) &&
               Close(high.saturation, 2.0f) && Close(high.gain[0], 1.5f) && Close(high.gain[1], 0.5f) &&
               Close(high.gain[2], 1.25f),
           "The settings' top values are their documented constants");
    settings = {};
    settings.brightness = 0.0;
    settings.contrast = 0.0;
    settings.saturation = 0.0;
    PostFxConstants low = MakePostFxConstants(settings);
    Expect(Close(low.brightness, -0.25f) && Close(low.contrast, 0.5f) && Close(low.saturation, 0.0f),
           "The settings' bottom values are their documented constants");
    settings = {};
    settings.sharpness = 250.0;
    settings.brightness = -40.0;
    settings.gain_red = std::nan("");
    PostFxConstants clamped = MakePostFxConstants(settings);
    Expect(Close(clamped.sharpness, 1.0f) && Close(clamped.brightness, -0.25f) && Close(clamped.gain[0], 1.0f),
           "Values outside 0-100 are clamped and a value that is no number is neutral");

    // Each setting alone makes the pass run.
    const auto alone = [](double ImageSettings::* field, double value) {
        ImageSettings one;
        one.*field = value;
        return one;
    };
    Expect(!ImageSettingsAreNeutral(alone(&ImageSettings::sharpness, 1.0)) &&
               PostFxHasSharpening(MakePostFxConstants(alone(&ImageSettings::sharpness, 1.0))) &&
               !PostFxHasColor(MakePostFxConstants(alone(&ImageSettings::sharpness, 1.0))),
           "Sharpness alone is sharpening without color");
    for (double ImageSettings::* field : {&ImageSettings::brightness, &ImageSettings::contrast,
                                          &ImageSettings::saturation, &ImageSettings::gain_red,
                                          &ImageSettings::gain_green, &ImageSettings::gain_blue}) {
        const PostFxConstants one = MakePostFxConstants(alone(field, 51.0));
        Expect(PostFxHasColor(one) && !PostFxHasSharpening(one) && !PostFxIsNeutral(one),
               "A color setting one step from neutral is color without sharpening");
    }

    Expect(PostFxSharpenPeak(0.0f) == 0.0f && Close(PostFxSharpenPeak(1.0f), -0.2f) &&
               Close(PostFxSharpenPeak(0.5f), -0.5f / 6.5f) && PostFxSharpenPeak(0.25f) > PostFxSharpenPeak(0.75f),
           "The neighbours' weight grows from nothing to a fifth");

    // The shader's constants.
    PostFxShaderConstants packed = PackPostFxConstants(high, 37, 21, 150, 99, true);
    Expect(packed.source_offset[0] == 37 && packed.source_offset[1] == 21 && packed.source_last[0] == 186 &&
               packed.source_last[1] == 119,
           "The constants carry the rectangle's first and last texel");
    Expect(packed.flags == (kPostFxFlagLinear | kPostFxFlagColor | kPostFxFlagSharpen) &&
               Close(packed.sharpen_peak, -0.2f) && Close(packed.contrast, 2.0f) && Close(packed.brightness, 0.25f) &&
               Close(packed.saturation, 2.0f) && Close(packed.gain[0], 1.5f) && Close(packed.gain[2], 1.25f),
           "The constants carry the color values, the weight and the flags");
    packed = PackPostFxConstants(neutral, 0, 0, 8, 8, true);
    Expect(packed.flags == 0 && packed.sharpen_peak == 0.0f, "Neutral constants set no flag, linear texels or not");
    PostFxConstants sharpen_only;
    sharpen_only.sharpness = 0.4f;
    packed = PackPostFxConstants(sharpen_only, 0, 0, 8, 8, true);
    Expect(packed.flags == kPostFxFlagSharpen, "Sharpening alone needs no encode");
    Expect(offsetof(PostFxShaderConstants, gain) == 16 && offsetof(PostFxShaderConstants, sharpen_peak) == 28 &&
               offsetof(PostFxShaderConstants, contrast) == 32 && offsetof(PostFxShaderConstants, flags) == 44,
           "The constants are laid out as the shader's buffer");

    // Frame Generation's copy.
    FrameGenColor color = MakeFrameGenColor(neutral);
    Expect(!color.active && color == FrameGenColor{}, "Neutral settings leave Frame Generation's output as it is");
    Expect(!color.Changes(), "...and nothing of an eye it composes changes");
    color = MakeFrameGenColor(sharpen_only);
    Expect(!color.active && color.Changes() && Close(color.sharpen_peak, PostFxSharpenPeak(0.4f)) &&
               color.sharpen_peak < 0.0f,
           "Sharpening alone: Frame Generation gets the weight for the eyes it composes, and no color math");
    color = MakeFrameGenColor(high);
    Expect(color.active && Close(color.gain[1], 0.5f) && Close(color.contrast, 2.0f) &&
               Close(color.brightness, 0.25f) && Close(color.saturation, 2.0f),
           "Frame Generation gets the color constants");
    Expect(Close(color.sharpen_peak, PostFxSharpenPeak(1.0f)) && color.Changes(),
           "...and the sharpening's weight with them");
    PostFxConstants color_only = high;
    color_only.sharpness = 0.0f;
    color = MakeFrameGenColor(color_only);
    Expect(color.active && color.sharpen_peak == 0.0f, "Color alone carries no sharpening");

    // What the status says of the sharpening.
    using enum ImageSharpening;
    Expect(ImageSharpeningFor(ImageState::kActive, false, false) == kOff &&
               ImageSharpeningFor(ImageState::kFrameGen, false, true) == kOff &&
               ImageSharpeningFor(ImageState::kOff, true, false) == kOff,
           "Sharpening that is not asked for is off, whatever the state");
    Expect(ImageSharpeningFor(ImageState::kActive, true, false) == kOn &&
               ImageSharpeningFor(ImageState::kFrameGen, true, true) == kOn,
           "Sharpening is on where the pass runs and where Frame Generation gives it to the eyes it composes");
    Expect(ImageSharpeningFor(ImageState::kPending, true, false) == kPending &&
               ImageSharpeningFor(ImageState::kFrameGen, true, false) == kPending,
           "Sharpening is pending before the first frame and while Frame Generation is not applying it");
    Expect(ImageSharpeningFor(ImageState::kUnsupported, true, false) == kUnavailable &&
               ImageSharpeningFor(ImageState::kFailed, true, true) == kUnavailable,
           "Sharpening is unavailable where the image cannot be processed");
    Expect(ImageSharpeningName(kOff) == "off" && ImageSharpeningName(kPending) == "pending" &&
               ImageSharpeningName(kOn) == "on" && ImageSharpeningName(kUnavailable) == "unavailable",
           "The sharpening's names are the app's");

    Expect(ImageStateName(ImageState::kOff) == "off" && ImageStateName(ImageState::kPending) == "pending" &&
               ImageStateName(ImageState::kActive) == "active" && ImageStateName(ImageState::kFrameGen) == "framegen" &&
               ImageStateName(ImageState::kUnsupported) == "unsupported" &&
               ImageStateName(ImageState::kFailed) == "failed",
           "The states have the app's names");
}

void TestReference() {
    PostFxConstants constants;
    float rgb[3] = {0.2f, 0.5f, 0.9f};
    PostFxApplyColor(constants, rgb);
    Expect(Close(rgb[0], 0.2f) && Close(rgb[1], 0.5f) && Close(rgb[2], 0.9f), "Neutral color math changes nothing");
    constants.gain[0] = 1.5f;
    constants.gain[2] = 0.5f;
    float gained[3] = {0.2f, 0.5f, 0.9f};
    PostFxApplyColor(constants, gained);
    Expect(Close(gained[0], 0.3f) && Close(gained[1], 0.5f) && Close(gained[2], 0.45f), "Gains multiply their channel");
    constants = {};
    constants.contrast = 2.0f;
    constants.brightness = 0.1f;
    float contrasted[3] = {0.25f, 0.5f, 0.75f};
    PostFxApplyColor(constants, contrasted);
    Expect(Close(contrasted[0], 0.1f) && Close(contrasted[1], 0.6f) && Close(contrasted[2], 1.1f),
           "Contrast turns about mid grey and brightness is added");
    constants = {};
    constants.saturation = 0.0f;
    float grey[3] = {1.0f, 0.0f, 0.0f};
    PostFxApplyColor(constants, grey);
    Expect(Close(grey[0], 0.2126f) && Close(grey[1], 0.2126f) && Close(grey[2], 0.2126f),
           "No saturation leaves the luma");
    constants.saturation = 2.0f;
    float vivid[3] = {0.6f, 0.4f, 0.4f};
    PostFxApplyColor(constants, vivid);
    const float luma = 0.2126f * 0.6f + 0.7152f * 0.4f + 0.0722f * 0.4f;
    Expect(Close(vivid[0], luma + (0.6f - luma) * 2.0f) && Close(vivid[1], luma + (0.4f - luma) * 2.0f),
           "Saturation scales the distance from the luma");

    // Sharpening: flat stays flat, a black and white edge stays (no headroom),
    // a soft edge steepens without leaving 0..1.
    const float flat[3] = {0.4f, 0.4f, 0.4f};
    float out[3];
    PostFxApplySharpen(1.0f, flat, flat, flat, flat, flat, out);
    Expect(Close(out[0], 0.4f), "A flat neighbourhood is not changed");
    const float black[3] = {0.0f, 0.0f, 0.0f};
    const float white[3] = {1.0f, 1.0f, 1.0f};
    PostFxApplySharpen(1.0f, black, black, black, white, black, out);
    Expect(Close(out[0], 0.0f), "Black beside white stays black");
    PostFxApplySharpen(1.0f, white, white, black, white, white, out);
    Expect(Close(out[0], 1.0f), "White beside black stays white");
    const float dark[3] = {0.25f, 0.25f, 0.25f};
    const float bright[3] = {0.75f, 0.75f, 0.75f};
    PostFxApplySharpen(1.0f, dark, dark, dark, bright, dark, out);
    Expect(out[0] < 0.25f && out[0] >= 0.0f, "The dark side of a soft edge gets darker, never below 0");
    const float darker = out[0];
    PostFxApplySharpen(0.3f, dark, dark, dark, bright, dark, out);
    Expect(out[0] < 0.25f && out[0] > darker, "Less sharpness changes it less");
    PostFxApplySharpen(1.0f, bright, bright, dark, bright, bright, out);
    Expect(out[0] > 0.75f && out[0] <= 1.0f, "The bright side gets brighter, never above 1");
    PostFxApplySharpen(0.0f, dark, dark, dark, bright, dark, out);
    Expect(Close(out[0], 0.25f), "No sharpness changes nothing");

    for (float value : {0.0f, 0.001f, 0.0031308f, 0.02f, 0.2f, 0.5f, 1.0f, 2.5f, -0.3f}) {
        Expect(Close(PostFxSrgbDecode(PostFxSrgbEncode(value)), value, 1e-4f * std::max(1.0f, std::fabs(value))),
               "The sRGB encoding decodes to the value it had");
    }
    Expect(Close(PostFxSrgbEncode(1.0f), 1.0f) && Close(PostFxSrgbEncode(0.0f), 0.0f) &&
               Close(PostFxSrgbEncode(0.2140f), 0.5f, 2e-3f) && PostFxSrgbEncode(-0.2140f) < -0.49f &&
               PostFxSrgbEncode(4.0f) > 1.5f,
           "The sRGB encoding keeps the sign and values above 1");
}

// ---- A stand-in runtime for the layer-owned targets ----

struct FakeRuntime {
    struct Swapchain {
        std::vector<void*> textures;
        std::int64_t format{0};
        std::uint32_t width{0};
        std::uint32_t height{0};
        std::uint32_t next{0};
        bool acquired{false};
        bool waited{false};
    };
    // Makes one image of a swapchain (the rig's API); null without a rig, when
    // the images are only named.
    std::function<void*(std::int64_t format, std::uint32_t width, std::uint32_t height)> make_image;
    XrStructureType image_type{XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR};
    std::map<XrSwapchain, Swapchain> swapchains;
    std::uintptr_t next_handle{0x1000};
    int creates{0}, destroys{0}, acquires{0}, waits{0}, releases{0};
    XrResult create_result{XR_SUCCESS};
    XrResult acquire_result{XR_SUCCESS};
    XrResult wait_result{XR_SUCCESS};
    XrSwapchainCreateInfo last_create{};
    XrDuration last_timeout{0};
};
FakeRuntime* runtime = nullptr;

XrResult XRAPI_CALL FakeCreate(XrSession, const XrSwapchainCreateInfo* info, XrSwapchain* swapchain) {
    ++runtime->creates;
    runtime->last_create = *info;
    if (XR_FAILED(runtime->create_result)) return runtime->create_result;
    FakeRuntime::Swapchain created;
    created.format = info->format;
    created.width = info->width;
    created.height = info->height;
    for (int i = 0; i < 2; ++i) {
        created.textures.push_back(runtime->make_image ? runtime->make_image(info->format, info->width, info->height)
                                                       : reinterpret_cast<void*>(runtime->next_handle + 0x100 + i));
    }
    *swapchain = reinterpret_cast<XrSwapchain>(runtime->next_handle++);
    runtime->swapchains[*swapchain] = created;
    return XR_SUCCESS;
}

XrResult XRAPI_CALL FakeEnumerate(XrSwapchain swapchain, std::uint32_t capacity, std::uint32_t* count,
                                  XrSwapchainImageBaseHeader* images) {
    const auto found = runtime->swapchains.find(swapchain);
    if (found == runtime->swapchains.end()) return XR_ERROR_HANDLE_INVALID;
    *count = static_cast<std::uint32_t>(found->second.textures.size());
    if (capacity == 0) return XR_SUCCESS;
    if (capacity < *count || images->type != runtime->image_type) return XR_ERROR_VALIDATION_FAILURE;
    for (std::uint32_t i = 0; i < *count; ++i) {
        if (runtime->image_type == XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR) {
            reinterpret_cast<XrSwapchainImageD3D11KHR*>(images)[i].texture =
                static_cast<ID3D11Texture2D*>(found->second.textures[i]);
        } else {
            reinterpret_cast<XrSwapchainImageD3D12KHR*>(images)[i].texture =
                static_cast<ID3D12Resource*>(found->second.textures[i]);
        }
    }
    return XR_SUCCESS;
}

XrResult XRAPI_CALL FakeAcquire(XrSwapchain swapchain, const XrSwapchainImageAcquireInfo*, std::uint32_t* index) {
    ++runtime->acquires;
    if (XR_FAILED(runtime->acquire_result)) return runtime->acquire_result;
    FakeRuntime::Swapchain& state = runtime->swapchains.at(swapchain);
    if (state.acquired) return XR_ERROR_CALL_ORDER_INVALID;
    state.acquired = true;
    *index = state.next;
    state.next = (state.next + 1) % static_cast<std::uint32_t>(state.textures.size());
    return XR_SUCCESS;
}

XrResult XRAPI_CALL FakeWait(XrSwapchain swapchain, const XrSwapchainImageWaitInfo* info) {
    ++runtime->waits;
    runtime->last_timeout = info->timeout;
    FakeRuntime::Swapchain& state = runtime->swapchains.at(swapchain);
    if (!state.acquired || state.waited) return XR_ERROR_CALL_ORDER_INVALID;
    state.waited = XR_SUCCEEDED(runtime->wait_result) && runtime->wait_result != XR_TIMEOUT_EXPIRED;
    return runtime->wait_result;
}

XrResult XRAPI_CALL FakeRelease(XrSwapchain swapchain, const XrSwapchainImageReleaseInfo*) {
    ++runtime->releases;
    FakeRuntime::Swapchain& state = runtime->swapchains.at(swapchain);
    if (!state.waited) return XR_ERROR_CALL_ORDER_INVALID;
    state.waited = false;
    state.acquired = false;
    return XR_SUCCESS;
}

LayerSwapchainCalls FakeCalls() {
    LayerSwapchainCalls calls;
    calls.session = reinterpret_cast<XrSession>(static_cast<std::uintptr_t>(0x5e55));
    calls.create = FakeCreate;
    calls.enumerate = FakeEnumerate;
    calls.acquire = FakeAcquire;
    calls.wait = FakeWait;
    calls.release = FakeRelease;
    calls.destroy = [](XrSwapchain swapchain) {
        ++runtime->destroys;
        runtime->swapchains.erase(swapchain);
        return XR_SUCCESS;
    };
    calls.wait_timeout = 25'000'000;
    return calls;
}

// Tracks what it is given and draws nothing.
class NamesOnlyGpu final : public SubmittedImageGpu {
  public:
    std::map<XrSwapchain, std::uint32_t> tracked;
    bool refuse_tracking{false};
    const char* Name() const override { return "names"; }
    SubmittedImageApi Api() const override { return SubmittedImageApi::kD3D11; }
    bool Track(XrSwapchain swapchain, const XrSwapchainImageBaseHeader*, std::uint32_t count,
               std::string& error) override {
        if (refuse_tracking) {
            error = "tracking refused";
            return false;
        }
        tracked[swapchain] = count;
        return true;
    }
    void Forget(XrSwapchain swapchain) override { tracked.erase(swapchain); }
    bool Tracked(XrSwapchain swapchain) const override { return tracked.count(swapchain) != 0; }
    std::uint64_t Readback(const SubmittedView&, std::string&) override { return 0; }
    ReadbackState Poll(std::uint64_t, SubmittedPixels&, std::string&) override { return ReadbackState::kNone; }
    void Finish(std::uint64_t) override {}
    void Reset() override { tracked.clear(); }
};

void TestTarget() {
    FakeRuntime fake;
    runtime = &fake;
    const LayerSwapchainCalls calls = FakeCalls();
    NamesOnlyGpu gpu;
    std::string error;
    Expect(!gpu.SupportsProcess() && !gpu.BeginProcess(error) && !error.empty(),
           "A backend without post-processing says so");

    LayerSwapchainTarget target;
    Expect(target.Ensure(calls, gpu, 640, 480, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, error) && error.empty(),
           "A target is made");
    const XrSwapchain first = target.swapchain;
    Expect(fake.creates == 1 && first != XR_NULL_HANDLE && target.width == 640 && target.height == 480 &&
               target.format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB && target.image_count == 2 && gpu.Tracked(first),
           "It has the size and format asked for and its images are tracked");
    Expect(fake.last_create.width == 640 && fake.last_create.height == 480 && fake.last_create.arraySize == 1 &&
               fake.last_create.sampleCount == 1 && fake.last_create.mipCount == 1 && fake.last_create.faceCount == 1 &&
               fake.last_create.format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB &&
               fake.last_create.usageFlags ==
                   (XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT),
           "The runtime is asked for one single-sampled image of the format, to draw into");
    Expect(target.Ensure(calls, gpu, 640, 480, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, error) && fake.creates == 1 &&
               target.swapchain == first,
           "The same size and format keeps the swapchain");

    // Acquire, wait, release.
    Expect(target.Acquire(calls, error) && target.image_index == 0 && fake.acquires == 1 && fake.waits == 1 &&
               fake.last_timeout == 25'000'000,
           "An image is acquired and waited for with the timeout");
    Expect(target.Release(calls) && fake.releases == 1, "It is released");
    Expect(target.Acquire(calls, error) && target.image_index == 1 && target.Release(calls), "The next image follows");

    // A wait that times out: the image stays acquired, and is not acquired again.
    fake.wait_result = XR_TIMEOUT_EXPIRED;
    Expect(!target.Acquire(calls, error) && target.Awaiting() && fake.acquires == 3 && fake.releases == 2 &&
               error.find("timed out") != std::string::npos,
           "A wait that times out leaves the image acquired and unreleased");
    Expect(!target.Acquire(calls, error) && fake.acquires == 3 && fake.waits == 4,
           "The next frame waits again without acquiring");
    fake.wait_result = XR_SUCCESS;
    Expect(target.Acquire(calls, error) && !target.Awaiting() && fake.acquires == 3 && target.image_index == 0 &&
               target.Release(calls) && fake.releases == 3,
           "Once the wait succeeds the same image is drawn and released");

    // A failed wait gives no permission to release. The next successful
    // wait is for the same acquired image.
    fake.wait_result = XR_ERROR_RUNTIME_FAILURE;
    Expect(!target.Acquire(calls, error) && target.Awaiting() && fake.releases == 3 && fake.acquires == 4,
           "A wait that fails leaves the acquired image pending");
    fake.wait_result = XR_SUCCESS;
    Expect(target.Acquire(calls, error) && target.image_index == 1 && fake.acquires == 4 &&
               target.Release(calls) && fake.releases == 4,
           "A retry draws and releases the original acquisition after its successful wait");
    fake.acquire_result = XR_ERROR_RUNTIME_FAILURE;
    const int waits_before = fake.waits;
    Expect(!target.Acquire(calls, error) && fake.waits == waits_before, "An acquire that fails is not waited for");
    fake.acquire_result = XR_SUCCESS;

    // A smaller size fits: the swapchain stays, whatever sizes follow (a
    // game that changes its render size from frame to frame).
    const std::uint32_t fitting[][2] = {{600, 450}, {320, 480}, {640, 1}, {1, 1}, {639, 479}, {640, 480}};
    for (const auto& size : fitting) {
        Expect(target.Ensure(calls, gpu, size[0], size[1], DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, error, 1280, 960) &&
                   fake.creates == 1 && fake.destroys == 0 && target.swapchain == first && target.width == 640 &&
                   target.height == 480,
               "A size that fits keeps the swapchain as it is");
    }
    // A larger size: made again, the old one destroyed and forgotten.
    Expect(target.Ensure(calls, gpu, 800, 600, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, error) && fake.creates == 2 &&
               fake.destroys == 1 && target.swapchain != first && !gpu.Tracked(first) && gpu.Tracked(target.swapchain) &&
               target.width == 800 && target.height == 600,
           "A larger size remakes the target and lets the old one go");
    // Outgrown with the largest size known: made of that at once, on the axis
    // that grew, so that every size after it fits.
    Expect(target.Ensure(calls, gpu, 801, 600, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, error, 1280, 960) &&
               fake.creates == 3 && fake.destroys == 2 && target.width == 1280 && target.height == 600 &&
               fake.last_create.width == 1280 && fake.last_create.height == 600,
           "An outgrown width is made of the largest width, the height kept");
    Expect(target.Ensure(calls, gpu, 900, 610, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, error, 1280, 960) &&
               fake.creates == 4 && target.width == 1280 && target.height == 960,
           "An outgrown height is made of the largest height");
    for (const std::uint32_t size : {1280u, 700u, 1100u, 1279u}) {
        Expect(target.Ensure(calls, gpu, size, size * 3 / 4, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, error, 1280, 960) &&
                   fake.creates == 4,
               "Every size up to the largest then fits");
    }
    // A rectangle past the largest size said (never the case for a view inside
    // its image): as large as asked.
    Expect(target.Ensure(calls, gpu, 1400, 100, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, error, 1280, 960) &&
               fake.creates == 5 && target.width == 1400 && target.height == 960,
           "A size past the largest known is made as asked");
    Expect(target.Ensure(calls, gpu, 800, 600, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, error) && fake.creates == 5,
           "And keeps what fits");
    target.Destroy(calls, &gpu);
    fake.creates = 1;
    fake.destroys = 0;
    Expect(target.Ensure(calls, gpu, 800, 600, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, error, 1280, 960) &&
               fake.creates == 2 && fake.destroys == 0 && target.width == 800 && target.height == 600,
           "The first target of a format is of the size asked, not the largest");
    fake.destroys = 1;
    Expect(target.Ensure(calls, gpu, 800, 600, DXGI_FORMAT_R10G10B10A2_UNORM, error) && fake.creates == 3 &&
               fake.destroys == 2 && target.format == DXGI_FORMAT_R10G10B10A2_UNORM,
           "Another format does too");

    // A size the runtime refuses is not asked for on every frame.
    fake.create_result = XR_ERROR_SIZE_INSUFFICIENT;
    Expect(!target.Ensure(calls, gpu, 4000, 4000, DXGI_FORMAT_R10G10B10A2_UNORM, error) && !error.empty() &&
               fake.creates == 4 && target.swapchain == XR_NULL_HANDLE && fake.destroys == 3,
           "A refused size leaves no target, with the reason");
    Expect(!target.Ensure(calls, gpu, 4000, 4000, DXGI_FORMAT_R10G10B10A2_UNORM, error) && error.empty() &&
               fake.creates == 4,
           "The refused size is not asked for again, and not reported again");
    Expect(!target.Acquire(calls, error), "Nothing is acquired without a swapchain");
    target.Forgive();
    Expect(!target.Ensure(calls, gpu, 4000, 4000, DXGI_FORMAT_R10G10B10A2_UNORM, error) && fake.creates == 5,
           "It is asked for again once forgiven");
    fake.create_result = XR_SUCCESS;
    Expect(target.Ensure(calls, gpu, 320, 240, DXGI_FORMAT_R10G10B10A2_UNORM, error) && fake.creates == 6,
           "Another size is asked for at once");

    // Images that cannot be tracked: the swapchain is destroyed again.
    gpu.refuse_tracking = true;
    const int destroys_before = fake.destroys;
    Expect(!target.Ensure(calls, gpu, 400, 300, DXGI_FORMAT_R10G10B10A2_UNORM, error) &&
               error == "tracking refused" && target.swapchain == XR_NULL_HANDLE &&
               fake.destroys == destroys_before + 2 && fake.swapchains.empty(),
           "A target whose images cannot be tracked is destroyed");
    gpu.refuse_tracking = false;
    Expect(target.Ensure(calls, gpu, 64, 64, DXGI_FORMAT_R8G8B8A8_UNORM, error), "A target is made again");
    target.Destroy(calls, &gpu);
    Expect(target.swapchain == XR_NULL_HANDLE && fake.swapchains.empty() && gpu.tracked.empty() &&
               target.width == 0,
           "Destroying it lets everything go");
    target.Destroy(calls, &gpu); // harmless
    Expect(!target.Ensure(LayerSwapchainCalls{}, gpu, 64, 64, DXGI_FORMAT_R8G8B8A8_UNORM, error),
           "Without the runtime's calls there is no target");
    // A runtime function that is missing: no target is made (nothing is
    // created), and a target is never acquired or released through it.
    for (int missing = 0; missing < 3; ++missing) {
        LayerSwapchainCalls partial = calls;
        if (missing == 0) {
            partial.acquire = nullptr;
        } else if (missing == 1) {
            partial.wait = nullptr;
        } else {
            partial.release = nullptr;
        }
        const int creates_before = fake.creates;
        Expect(!target.Ensure(partial, gpu, 64, 64, DXGI_FORMAT_R8G8B8A8_UNORM, error) &&
                   fake.creates == creates_before && target.swapchain == XR_NULL_HANDLE,
               "Without the runtime's acquire, wait or release there is no target");
    }
    Expect(target.Ensure(calls, gpu, 64, 64, DXGI_FORMAT_R8G8B8A8_UNORM, error), "A target is made once more");
    {
        LayerSwapchainCalls partial = calls;
        partial.acquire = nullptr;
        partial.release = nullptr;
        Expect(!target.Acquire(partial, error) && !error.empty() && !target.Release(partial),
               "A target is not acquired or released through a function that is not there");
    }
    target.Destroy(calls, &gpu);
    runtime = nullptr;
}

// ---- WARP ----

std::uint8_t Pattern(std::uint32_t x, std::uint32_t y, std::uint32_t slice, std::uint32_t channel) {
    // Smooth enough to leave sharpening headroom, different per channel and slice.
    const double wave = std::sin(x * (0.11 + 0.03 * channel) + slice) + std::cos(y * (0.07 + 0.02 * channel));
    return static_cast<std::uint8_t>(std::clamp(128.0 + wave * 45.0 + ((x * 7 + y * 13 + channel * 5) % 9), 0.0, 255.0));
}

std::vector<std::uint8_t> PatternImage(std::uint32_t width, std::uint32_t height, std::uint32_t slice) {
    std::vector<std::uint8_t> data(static_cast<std::size_t>(width) * height * 4);
    for (std::uint32_t y = 0; y < height; ++y) {
        for (std::uint32_t x = 0; x < width; ++x) {
            for (std::uint32_t c = 0; c < 4; ++c) {
                data[(static_cast<std::size_t>(y) * width + x) * 4 + c] = c == 3 ? static_cast<std::uint8_t>(x + y) : Pattern(x, y, slice, c);
            }
        }
    }
    return data;
}

std::int64_t Typeless(std::int64_t format) {
    switch (format) {
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return DXGI_FORMAT_R8G8B8A8_TYPELESS;
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8A8_TYPELESS;
    case DXGI_FORMAT_R10G10B10A2_UNORM: return DXGI_FORMAT_R10G10B10A2_TYPELESS;
    case DXGI_FORMAT_R16G16B16A16_FLOAT: return DXGI_FORMAT_R16G16B16A16_TYPELESS;
    default: return format;
    }
}

// What the two APIs' tests need of a device: source images as a runtime makes
// them, filled from the CPU, and the stand-in runtime's target images.
struct Rig {
    virtual ~Rig() = default;
    virtual SubmittedImageApi Api() const = 0;
    // An image of `slices` slices in the format's typeless family (or as given
    // with `typed`), registered with the stand-in runtime's enumeration.
    virtual void* Image(std::int64_t format, std::uint32_t width, std::uint32_t height, std::uint32_t slices,
                        std::uint32_t samples, bool readable) = 0;
    virtual void Fill(void* image, std::int64_t typed_format, std::uint32_t slice, const void* data,
                      std::uint32_t bytes_per_texel) = 0;
    virtual void ReleaseImages() = 0;
    // Lets the GPU finish what was submitted.
    virtual void Idle() = 0;
};

struct Harness {
    Rig& rig;
    SubmittedImageGpu& gpu;
    FakeRuntime fake;
    LayerSwapchainCalls calls;
    std::uintptr_t next_source{0x10};

    Harness(Rig& rig, SubmittedImageGpu& gpu) : rig(rig), gpu(gpu) {
        runtime = &fake;
        fake.image_type = rig.Api() == SubmittedImageApi::kD3D11 ? XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR
                                                                 : XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR;
        fake.make_image = [&rig](std::int64_t format, std::uint32_t width, std::uint32_t height) {
            return rig.Image(format, width, height, 1, 1, true);
        };
        calls = FakeCalls();
    }
    ~Harness() { runtime = nullptr; }

    // A game's swapchain of one image, tracked.
    XrSwapchain Source(std::int64_t format, std::uint32_t width, std::uint32_t height, std::uint32_t slices,
                       std::uint32_t samples = 1, bool readable = true) {
        FakeRuntime::Swapchain created;
        created.format = format;
        created.width = width;
        created.height = height;
        created.textures.push_back(rig.Image(format, width, height, slices, samples, readable));
        const XrSwapchain swapchain = reinterpret_cast<XrSwapchain>(next_source++);
        fake.swapchains[swapchain] = created;
        std::string error;
        Expect(TrackSubmittedSwapchain(gpu, swapchain, FakeEnumerate, error), "A source swapchain is tracked: " + error);
        return swapchain;
    }
    void* SourceImage(XrSwapchain swapchain) { return fake.swapchains.at(swapchain).textures[0]; }

    static SubmittedView View(XrSwapchain swapchain, std::int64_t format, std::uint32_t width, std::uint32_t height,
                              std::uint32_t slices, std::uint32_t slice, XrRect2Di rect, std::uint32_t samples = 1) {
        SubmittedView view;
        view.resolved = true;
        view.swapchain = swapchain;
        view.array_slice = slice;
        view.rect = rect;
        view.format = format;
        view.width = width;
        view.height = height;
        view.array_size = slices;
        view.sample_count = samples;
        return view;
    }

    // The target's acquired image read back, whole or its top-left `width`
    // x `height` texels: rows of width * bytes.
    std::vector<std::uint8_t> Read(const LayerSwapchainTarget& target, std::uint32_t bytes_per_texel,
                                   std::uint32_t width = 0, std::uint32_t height = 0) {
        if (width == 0) width = target.width;
        if (height == 0) height = target.height;
        SubmittedView view = View(target.swapchain, target.format, target.width, target.height, 1, 0,
                                  {{0, 0}, {static_cast<int>(width), static_cast<int>(height)}});
        view.image_index = target.image_index;
        std::string error;
        const std::uint64_t ticket = gpu.Readback(view, error);
        Expect(ticket != 0, "The target is read back: " + error);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        SubmittedPixels pixels;
        for (;;) {
            const ReadbackState state = gpu.Poll(ticket, pixels, error);
            if (state == ReadbackState::kReady) break;
            Expect(state == ReadbackState::kPending, "The readback fails: " + error);
            Expect(std::chrono::steady_clock::now() < deadline, "The readback never finishes");
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        std::vector<std::uint8_t> out(static_cast<std::size_t>(width) * height * bytes_per_texel);
        for (std::uint32_t y = 0; y < height; ++y) {
            std::memcpy(out.data() + static_cast<std::size_t>(y) * width * bytes_per_texel,
                        pixels.data + static_cast<std::size_t>(y) * pixels.row_pitch,
                        static_cast<std::size_t>(width) * bytes_per_texel);
        }
        gpu.Finish(ticket);
        return out;
    }

    // One frame's pass for one view, as the layer runs it; the processed
    // rectangle's texels (the top-left part of a target that is larger).
    std::vector<std::uint8_t> Run(const SubmittedView& view, LayerSwapchainTarget& target,
                                  const PostFxConstants& constants, std::uint32_t bytes_per_texel = 4) {
        std::string error;
        Expect(target.Ensure(calls, gpu, static_cast<std::uint32_t>(view.rect.extent.width),
                             static_cast<std::uint32_t>(view.rect.extent.height), view.format, error),
               "The target is made: " + error);
        Expect(target.Acquire(calls, error), "The target's image is acquired: " + error);
        Expect(gpu.BeginProcess(error), "The pass begins: " + error);
        Expect(gpu.Process(view, target, constants, error), "The view is processed: " + error);
        Expect(gpu.EndProcess(error), "The pass ends: " + error);
        Expect(target.Release(calls), "The target's image is released");
        return Read(target, bytes_per_texel, static_cast<std::uint32_t>(view.rect.extent.width),
                    static_cast<std::uint32_t>(view.rect.extent.height));
    }
};

// The 8-bit reference: sharpening on the view's values (linear for an sRGB
// format), then the color math on display-encoded values.
struct Reference {
    std::uint32_t width{0}, height{0};
    std::vector<std::uint8_t> source; // RGBA rows of the whole image's slice
    bool srgb{false};

    float Value(int x, int y, int c, const XrRect2Di& rect) const {
        x = std::clamp(x, rect.offset.x, rect.offset.x + rect.extent.width - 1);
        y = std::clamp(y, rect.offset.y, rect.offset.y + rect.extent.height - 1);
        const float stored = source[(static_cast<std::size_t>(y) * width + x) * 4 + c] / 255.0f;
        return srgb ? PostFxSrgbDecode(stored) : stored;
    }
    // The expected RGB of the rectangle's texel (x, y), each 0..255, unrounded.
    void At(const PostFxConstants& constants, const XrRect2Di& rect, int x, int y, float out[3]) const {
        const int sx = rect.offset.x + x, sy = rect.offset.y + y;
        float taps[5][3];
        const int offsets[5][2] = {{0, 0}, {0, -1}, {-1, 0}, {1, 0}, {0, 1}};
        for (int t = 0; t < 5; ++t) {
            for (int c = 0; c < 3; ++c) taps[t][c] = Value(sx + offsets[t][0], sy + offsets[t][1], c, rect);
        }
        float color[3] = {taps[0][0], taps[0][1], taps[0][2]};
        if (PostFxHasSharpening(constants)) {
            PostFxApplySharpen(constants.sharpness, taps[0], taps[1], taps[2], taps[3], taps[4], color);
        }
        if (PostFxHasColor(constants)) {
            if (srgb) {
                for (float& c : color) c = PostFxSrgbEncode(c);
            }
            PostFxApplyColor(constants, color);
        } else if (srgb) {
            for (float& c : color) c = PostFxSrgbEncode(c);
        }
        for (int c = 0; c < 3; ++c) out[c] = std::clamp(color[c], 0.0f, 1.0f) * 255.0f;
    }
};

// The largest difference from the reference over the rectangle, in 8-bit steps.
float WorstDifference(const std::vector<std::uint8_t>& processed, const Reference& reference,
                      const PostFxConstants& constants, const XrRect2Di& rect, bool bgra = false) {
    float worst = 0.0f;
    for (int y = 0; y < rect.extent.height; ++y) {
        for (int x = 0; x < rect.extent.width; ++x) {
            float expected[3];
            reference.At(constants, rect, x, y, expected);
            const std::uint8_t* texel = &processed[(static_cast<std::size_t>(y) * rect.extent.width + x) * 4];
            for (int c = 0; c < 3; ++c) {
                worst = std::max(worst, std::fabs(expected[c] - texel[bgra ? 2 - c : c]));
            }
        }
    }
    return worst;
}

std::uint16_t Half(float value) {
    std::uint32_t bits;
    std::memcpy(&bits, &value, 4);
    const std::uint32_t sign = (bits >> 16) & 0x8000u;
    const int exponent = static_cast<int>((bits >> 23) & 0xff) - 127 + 15;
    const std::uint32_t mantissa = bits & 0x7fffffu;
    if (value == 0.0f) return static_cast<std::uint16_t>(sign);
    if (exponent <= 0) return static_cast<std::uint16_t>(sign);
    if (exponent >= 31) return static_cast<std::uint16_t>(sign | 0x7c00u);
    return static_cast<std::uint16_t>(sign | (exponent << 10) | (mantissa >> 13));
}

void PassTests(Rig& rig, SubmittedImageGpu& gpu, const std::string& api) {
    Harness harness(rig, gpu);
    std::string error;
    Expect(gpu.SupportsProcess(), api + " has post-processing");

    const std::uint32_t width = 96, height = 64;
    PostFxConstants neutral;
    PostFxConstants color;
    color.gain[0] = 1.3f;
    color.gain[1] = 0.9f;
    color.gain[2] = 0.6f;
    color.contrast = 1.4f;
    color.brightness = -0.05f;
    color.saturation = 1.5f;
    PostFxConstants sharpen;
    sharpen.sharpness = 0.8f;
    PostFxConstants both = color;
    both.sharpness = 1.0f;

    // A typeless two-slice array viewed as UNORM, a sub-rectangle of slice 1.
    {
        const XrSwapchain source = harness.Source(DXGI_FORMAT_R8G8B8A8_UNORM, width, height, 2);
        Reference reference{width, height, PatternImage(width, height, 1), false};
        rig.Fill(harness.SourceImage(source), DXGI_FORMAT_R8G8B8A8_UNORM, 0, PatternImage(width, height, 0).data(), 4);
        rig.Fill(harness.SourceImage(source), DXGI_FORMAT_R8G8B8A8_UNORM, 1, reference.source.data(), 4);
        const XrRect2Di rect{{17, 9}, {60, 40}};
        const SubmittedView view = Harness::View(source, DXGI_FORMAT_R8G8B8A8_UNORM, width, height, 2, 1, rect);
        LayerSwapchainTarget target;

        std::vector<std::uint8_t> out = harness.Run(view, target, neutral);
        bool identical = true, alpha = true;
        for (int y = 0; y < rect.extent.height; ++y) {
            for (int x = 0; x < rect.extent.width; ++x) {
                const std::uint8_t* got = &out[(static_cast<std::size_t>(y) * rect.extent.width + x) * 4];
                const std::uint8_t* was =
                    &reference.source[(static_cast<std::size_t>(y + rect.offset.y) * width + x + rect.offset.x) * 4];
                for (int c = 0; c < 3; ++c) identical = identical && std::abs(got[c] - was[c]) <= 1;
                alpha = alpha && got[3] == was[3];
            }
        }
        Expect(identical, api + ": neutral settings give the rectangle's texels of its slice, within one step");
        Expect(alpha, api + ": alpha is the pixel's own");

        out = harness.Run(view, target, color);
        float worst = WorstDifference(out, reference, color, rect);
        Expect(worst <= 1.0f, api + ": gains, contrast, brightness and saturation match the reference (worst " +
                                  std::to_string(worst) + ")");
        bool changed = false;
        for (std::size_t i = 0; i < out.size() && !changed; i += 4) {
            const std::size_t x = (i / 4) % rect.extent.width, y = (i / 4) / rect.extent.width;
            changed = std::abs(out[i] - reference.source[((y + rect.offset.y) * width + x + rect.offset.x) * 4]) > 8;
        }
        Expect(changed, api + ": the color settings change the image");

        out = harness.Run(view, target, sharpen);
        worst = WorstDifference(out, reference, sharpen, rect);
        Expect(worst <= 1.0f, api + ": sharpening matches the reference, its taps kept inside the rectangle (worst " +
                                  std::to_string(worst) + ")");
        out = harness.Run(view, target, both);
        worst = WorstDifference(out, reference, both, rect);
        Expect(worst <= 1.5f, api + ": sharpening and color together match the reference (worst " +
                                  std::to_string(worst) + ")");
        Expect(harness.fake.creates == 1, api + ": one target serves every frame of the same rectangle");

        // The whole image, and one texel.
        const XrRect2Di whole{{0, 0}, {static_cast<int>(width), static_cast<int>(height)}};
        out = harness.Run(Harness::View(source, DXGI_FORMAT_R8G8B8A8_UNORM, width, height, 2, 1, whole), target, both);
        worst = WorstDifference(out, reference, both, whole);
        Expect(worst <= 1.5f && harness.fake.creates == 2, api + ": the whole image matches too, in a target remade for it");
        const XrRect2Di one{{95, 63}, {1, 1}};
        out = harness.Run(Harness::View(source, DXGI_FORMAT_R8G8B8A8_UNORM, width, height, 2, 1, one), target, both);
        Expect(WorstDifference(out, reference, both, one) <= 1.5f, api + ": a rectangle of one texel is processed");
        target.Destroy(harness.calls, &gpu);

        // Drawn at the rectangle's own offset of a target that reaches as far
        // (a view that carries depth): the same texels, there and nowhere else.
        {
            LayerSwapchainTarget placed;
            Expect(placed.Ensure(harness.calls, gpu, static_cast<std::uint32_t>(rect.offset.x + rect.extent.width),
                                 static_cast<std::uint32_t>(rect.offset.y + rect.extent.height), view.format, error),
                   "A target that reaches the rectangle's far corner is made: " + error);
            const std::uint32_t placed_width = placed.width, placed_height = placed.height;
            // What the target holds before: every image of it, so the one
            // drawn into is known whichever it is.
            std::vector<std::uint8_t> before;
            Expect(placed.Acquire(harness.calls, error), "The target's image is acquired: " + error);
            Expect(gpu.BeginProcess(error), "The pass begins: " + error);
            placed.offset_x = rect.offset.x + 1;
            placed.offset_y = rect.offset.y;
            std::string refused;
            Expect(!gpu.Process(view, placed, both, refused) && !refused.empty(),
                   api + ": a rectangle that does not fit at the target's offset is refused");
            placed.offset_x = rect.offset.x;
            Expect(gpu.Process(view, placed, neutral, error), api + ": the view is drawn at the offset: " + error);
            Expect(gpu.EndProcess(error) && placed.Release(harness.calls), "The pass ends: " + error);
            before = harness.Read(placed, 4);
            Expect(placed.Acquire(harness.calls, error) && gpu.BeginProcess(error) &&
                       gpu.Process(view, placed, both, error) && gpu.EndProcess(error) && placed.Release(harness.calls),
                   api + ": the view is processed at the offset: " + error);
            const std::vector<std::uint8_t> all = harness.Read(placed, 4);
            std::vector<std::uint8_t> part(static_cast<std::size_t>(rect.extent.width) * rect.extent.height * 4);
            for (int y = 0; y < rect.extent.height; ++y) {
                std::memcpy(part.data() + static_cast<std::size_t>(y) * rect.extent.width * 4,
                            all.data() + (static_cast<std::size_t>(y + rect.offset.y) * placed_width + rect.offset.x) * 4,
                            static_cast<std::size_t>(rect.extent.width) * 4);
            }
            worst = WorstDifference(part, reference, both, rect);
            std::string detail;
            if (worst > 1.5f) {
                int wx = 0, wy = 0, wc = 0, wgot = 0;
                float wexp = 0.0f, wmax = -1.0f;
                for (int y = 0; y < rect.extent.height; ++y) {
                    for (int x = 0; x < rect.extent.width; ++x) {
                        float expected[3];
                        reference.At(both, rect, x, y, expected);
                        const std::uint8_t* texel =
                            &part[(static_cast<std::size_t>(y) * rect.extent.width + x) * 4];
                        for (int c = 0; c < 3; ++c) {
                            const float d = std::fabs(expected[c] - texel[c]);
                            if (d > wmax) {
                                wmax = d;
                                wx = x;
                                wy = y;
                                wc = c;
                                wgot = texel[c];
                                wexp = expected[c];
                            }
                        }
                    }
                }
                detail = ", img=" + std::to_string(placed.image_index) + " at (" + std::to_string(wx) + "," +
                         std::to_string(wy) + ") c=" + std::to_string(wc) + " got=" + std::to_string(wgot) +
                         " exp=" + std::to_string(wexp);
            }
            Expect(worst <= 1.5f, api + ": drawn at an offset the rectangle matches the reference (worst " +
                                      std::to_string(worst) + detail + ")");
            // Nothing is drawn above or to the left of the rectangle: the
            // texels there are whatever the image held, never the picture
            // shifted to the corner.
            float corner_worst = 0.0f;
            for (int y = 0; y < rect.offset.y; ++y) {
                for (int x = 0; x < rect.extent.width; ++x) {
                    float expected[3];
                    reference.At(both, rect, x, y, expected);
                    const std::uint8_t* texel = &all[(static_cast<std::size_t>(y) * placed_width + x) * 4];
                    for (int c = 0; c < 3; ++c) corner_worst = std::max(corner_worst, std::fabs(expected[c] - texel[c]));
                }
            }
            Expect(corner_worst > 8.0f && placed_height >= static_cast<std::uint32_t>(rect.offset.y + rect.extent.height),
                   api + ": the picture is not at the target's corner");
            (void)before;
            placed.Destroy(harness.calls, &gpu);
        }
    }

    // Sharpening on edges: black beside white is left alone (bounded by the
    // local minimum and maximum), nothing outside the rectangle is read, and a
    // soft edge steepens.
    {
        const XrSwapchain source = harness.Source(DXGI_FORMAT_R8G8B8A8_UNORM, width, height, 1);
        std::vector<std::uint8_t> step(static_cast<std::size_t>(width) * height * 4);
        for (std::uint32_t y = 0; y < height; ++y) {
            for (std::uint32_t x = 0; x < width; ++x) {
                // Columns 0-39 black, 40-55 white; 56 on: a soft edge 64, 128, 192 and bright beyond.
                const std::uint8_t value = x < 40 ? 0 : x < 56 ? 255 : x < 70 ? 64 : x == 70 ? 128 : 192;
                std::uint8_t* texel = &step[(static_cast<std::size_t>(y) * width + x) * 4];
                texel[0] = texel[1] = texel[2] = value;
                texel[3] = 255;
            }
        }
        rig.Fill(harness.SourceImage(source), DXGI_FORMAT_R8G8B8A8_UNORM, 0, step.data(), 4);
        PostFxConstants strongest;
        strongest.sharpness = 1.0f;
        LayerSwapchainTarget target;
        const XrRect2Di edge{{30, 4}, {20, 20}};
        std::vector<std::uint8_t> out =
            harness.Run(Harness::View(source, DXGI_FORMAT_R8G8B8A8_UNORM, width, height, 1, 0, edge), target, strongest);
        bool bounded = true;
        for (int y = 0; y < 20; ++y) {
            for (int x = 0; x < 20; ++x) {
                bounded = bounded && out[(y * 20 + x) * 4] == (x < 10 ? 0 : 255);
            }
        }
        Expect(bounded, api + ": a black and white step edge is neither overshot nor blurred");

        // A rectangle of black whose neighbours outside are white: still black.
        const XrRect2Di inside{{20, 0}, {20, 30}};
        out = harness.Run(Harness::View(source, DXGI_FORMAT_R8G8B8A8_UNORM, width, height, 1, 0, inside), target, strongest);
        Expect(std::all_of(out.begin(), out.end(), [i = 0](std::uint8_t v) mutable { return (i++ % 4 == 3) || v == 0; }),
               api + ": a rectangle beside brighter texels reads none of them");
        // A flat grey rectangle beside the edge's other values: unchanged.
        const XrRect2Di flat{{56, 10}, {14, 10}};
        out = harness.Run(Harness::View(source, DXGI_FORMAT_R8G8B8A8_UNORM, width, height, 1, 0, flat), target, strongest);
        Expect(std::all_of(out.begin(), out.end(), [i = 0](std::uint8_t v) mutable { return (i++ % 4 == 3) || v == 64; }),
               api + ": a flat rectangle is unchanged up to its edge");

        const XrRect2Di soft{{60, 10}, {20, 8}};
        out = harness.Run(Harness::View(source, DXGI_FORMAT_R8G8B8A8_UNORM, width, height, 1, 0, soft), target, strongest);
        const auto at = [&](int x) { return static_cast<int>(out[(3 * 20 + x) * 4]); };
        // Rectangle x: 9 is the last 64, 10 the 128, 11 the first 192.
        Expect(at(5) == 64 && at(15) == 192, api + ": away from the soft edge nothing changes");
        Expect(at(9) < 64 && at(11) > 192 && at(9) >= 0 && at(11) <= 255,
               api + ": the soft edge is steepened on both sides, inside the range");
        Reference reference{width, height, step, false};
        Expect(WorstDifference(out, reference, strongest, soft) <= 1.0f, api + ": the soft edge matches the reference");
        PostFxConstants mild;
        mild.sharpness = 0.3f;
        const int strong_dark = at(9);
        out = harness.Run(Harness::View(source, DXGI_FORMAT_R8G8B8A8_UNORM, width, height, 1, 0, soft), target, mild);
        Expect(at(9) < 64 && at(9) > strong_dark, api + ": less sharpness steepens less");
        target.Destroy(harness.calls, &gpu);
    }

    // An sRGB format: the view's texels are linear, the color math is done on
    // the stored (display-encoded) values, and what comes out is stored again.
    {
        const XrSwapchain source = harness.Source(DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, width, height, 1);
        Reference reference{width, height, PatternImage(width, height, 2), true};
        rig.Fill(harness.SourceImage(source), DXGI_FORMAT_R8G8B8A8_UNORM, 0, reference.source.data(), 4);
        const XrRect2Di rect{{4, 6}, {80, 50}};
        const SubmittedView view = Harness::View(source, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, width, height, 1, 0, rect);
        LayerSwapchainTarget target;
        // The color path with nothing to change: decode, encode, decode, encode.
        PostFxConstants trace;
        trace.brightness = 0.0002f;
        std::vector<std::uint8_t> out = harness.Run(view, target, trace);
        float worst = WorstDifference(out, reference, trace, rect);
        Expect(worst <= 1.0f, api + ": an sRGB image survives the round trip through the color math (worst " +
                                  std::to_string(worst) + ")");
        out = harness.Run(view, target, neutral);
        Expect(WorstDifference(out, reference, neutral, rect) <= 1.0f, api + ": neutral is the sRGB image itself");
        out = harness.Run(view, target, color);
        worst = WorstDifference(out, reference, color, rect);
        Expect(worst <= 1.0f, api + ": the color math on an sRGB image matches the reference on its stored values (worst " +
                                  std::to_string(worst) + ")");
        out = harness.Run(view, target, both);
        worst = WorstDifference(out, reference, both, rect);
        Expect(worst <= 2.0f, api + ": sharpening an sRGB image works on its linear values (worst " +
                                  std::to_string(worst) + ")");
        Expect(harness.fake.swapchains.at(target.swapchain).format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB,
               api + ": the target has the source's format");
        target.Destroy(harness.calls, &gpu);
    }

    // Blue first.
    {
        const XrSwapchain source = harness.Source(DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, width, height, 1);
        const std::vector<std::uint8_t> rgba = PatternImage(width, height, 3);
        std::vector<std::uint8_t> bgra = rgba;
        for (std::size_t i = 0; i < bgra.size(); i += 4) std::swap(bgra[i], bgra[i + 2]);
        rig.Fill(harness.SourceImage(source), DXGI_FORMAT_B8G8R8A8_UNORM, 0, bgra.data(), 4);
        Reference reference{width, height, rgba, true};
        const XrRect2Di rect{{0, 0}, {static_cast<int>(width), static_cast<int>(height)}};
        LayerSwapchainTarget target;
        const std::vector<std::uint8_t> out = harness.Run(
            Harness::View(source, DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, width, height, 1, 0, rect), target, color);
        const float worst = WorstDifference(out, reference, color, rect, true);
        Expect(worst <= 1.0f, api + ": a blue-first image gets each gain on its own channel (worst " +
                                  std::to_string(worst) + ")");
        target.Destroy(harness.calls, &gpu);
    }

    // 10-bit: neutral keeps every step.
    {
        const std::uint32_t w = 32, h = 16;
        const XrSwapchain source = harness.Source(DXGI_FORMAT_R10G10B10A2_UNORM, w, h, 1);
        std::vector<std::uint32_t> texels(w * h);
        for (std::uint32_t i = 0; i < w * h; ++i) {
            texels[i] = (i * 2u % 1024u) | (((1023u - i) % 1024u) << 10) | ((i * 5u % 1024u) << 20) | (3u << 30);
        }
        rig.Fill(harness.SourceImage(source), DXGI_FORMAT_R10G10B10A2_UNORM, 0, texels.data(), 4);
        LayerSwapchainTarget target;
        const XrRect2Di rect{{0, 0}, {static_cast<int>(w), static_cast<int>(h)}};
        const std::vector<std::uint8_t> out =
            harness.Run(Harness::View(source, DXGI_FORMAT_R10G10B10A2_UNORM, w, h, 1, 0, rect), target, neutral);
        Expect(std::memcmp(out.data(), texels.data(), out.size()) == 0, api + ": a 10-bit image is kept exactly when neutral");
        target.Destroy(harness.calls, &gpu);
    }

    // Half float: values above 1 and below 0 are neither clamped by the pass
    // nor by its target.
    {
        const std::uint32_t w = 8, h = 4;
        const XrSwapchain source = harness.Source(DXGI_FORMAT_R16G16B16A16_FLOAT, w, h, 1);
        const float values[4] = {0.25f, 1.0f, 3.0f, -0.5f};
        std::vector<std::uint16_t> texels(w * h * 4);
        for (std::uint32_t i = 0; i < w * h; ++i) {
            texels[i * 4 + 0] = Half(values[i % 4]);
            texels[i * 4 + 1] = Half(values[(i + 1) % 4]);
            texels[i * 4 + 2] = Half(values[(i + 2) % 4]);
            texels[i * 4 + 3] = Half(0.5f);
        }
        rig.Fill(harness.SourceImage(source), DXGI_FORMAT_R16G16B16A16_FLOAT, 0, texels.data(), 8);
        LayerSwapchainTarget target;
        const XrRect2Di rect{{0, 0}, {static_cast<int>(w), static_cast<int>(h)}};
        const SubmittedView view = Harness::View(source, DXGI_FORMAT_R16G16B16A16_FLOAT, w, h, 1, 0, rect);
        std::vector<std::uint8_t> out = harness.Run(view, target, neutral, 8);
        Expect(std::memcmp(out.data(), texels.data(), out.size()) == 0, api + ": a half-float image is kept exactly when neutral");
        PostFxConstants gain;
        gain.gain[0] = gain.gain[1] = gain.gain[2] = 1.25f;
        out = harness.Run(view, target, gain, 8);
        bool matches = true;
        float brightest = 0.0f, darkest = 0.0f;
        for (std::uint32_t i = 0; i < w * h; ++i) {
            for (int c = 0; c < 3; ++c) {
                std::uint16_t half;
                std::memcpy(&half, &out[(i * 4 + c) * 2], 2);
                const float got = HalfToFloat(half);
                float expected[3] = {PostFxSrgbEncode(values[i % 4]), PostFxSrgbEncode(values[(i + 1) % 4]),
                                     PostFxSrgbEncode(values[(i + 2) % 4])};
                PostFxApplyColor(gain, expected);
                const float want = PostFxSrgbDecode(expected[c]);
                matches = matches && std::fabs(got - want) <= 0.01f * std::max(1.0f, std::fabs(want));
                brightest = std::max(brightest, got);
                darkest = std::min(darkest, got);
            }
            std::uint16_t alpha;
            std::memcpy(&alpha, &out[(i * 4 + 3) * 2], 2);
            matches = matches && alpha == Half(0.5f);
        }
        Expect(matches, api + ": the color math on a half-float image matches the reference");
        Expect(brightest > 3.0f && darkest < -0.4f, api + ": values above 1 and below 0 survive it");
        // Sharpening leaves values outside 0..1 as they are.
        out = harness.Run(view, target, sharpen, 8);
        std::uint16_t first;
        std::memcpy(&first, &out[2 * 2], 2);
        Expect(Close(HalfToFloat(first), 3.0f, 0.01f), api + ": sharpening leaves a neighbourhood above 1 alone");
        target.Destroy(harness.calls, &gpu);
    }

    // What is refused, each leaving the pass usable.
    {
        const XrSwapchain source = harness.Source(DXGI_FORMAT_R8G8B8A8_UNORM, width, height, 1);
        rig.Fill(harness.SourceImage(source), DXGI_FORMAT_R8G8B8A8_UNORM, 0, PatternImage(width, height, 0).data(), 4);
        const XrRect2Di rect{{0, 0}, {32, 32}};
        const SubmittedView view = Harness::View(source, DXGI_FORMAT_R8G8B8A8_UNORM, width, height, 1, 0, rect);
        LayerSwapchainTarget target;
        Expect(target.Ensure(harness.calls, gpu, 32, 32, DXGI_FORMAT_R8G8B8A8_UNORM, error) &&
                   target.Acquire(harness.calls, error),
               "A target is ready");
        Expect(!gpu.Process(view, target, color, error) && !error.empty(), api + ": nothing is drawn before the pass begins");
        Expect(gpu.BeginProcess(error), "The pass begins: " + error);
        const auto refused = [&](SubmittedView bad, const LayerSwapchainTarget& into, const std::string& what) {
            std::string why;
            Expect(!gpu.Process(bad, into, color, why) && !why.empty(), api + ": " + what + " is refused");
        };
        SubmittedView bad = view;
        bad.swapchain = reinterpret_cast<XrSwapchain>(static_cast<std::uintptr_t>(0x999));
        refused(bad, target, "an untracked swapchain");
        bad = view;
        bad.image_index = 5;
        refused(bad, target, "an image index outside the swapchain");
        bad = view;
        bad.array_slice = 1;
        refused(bad, target, "a slice outside the array");
        bad = view;
        bad.rect = {{80, 40}, {32, 32}};
        refused(bad, target, "a rectangle outside the image");
        bad = view;
        bad.rect = {{0, 0}, {33, 32}};
        refused(bad, target, "a rectangle wider than the target");
        bad = view;
        bad.rect = {{0, 0}, {32, 40}};
        refused(bad, target, "a rectangle higher than the target");
        bad = view;
        bad.format = DXGI_FORMAT_R11G11B10_FLOAT;
        refused(bad, target, "a format that is not processed");
        bad = view;
        bad.format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        refused(bad, target, "a format that is not the image's");
        LayerSwapchainTarget untracked = target;
        untracked.swapchain = reinterpret_cast<XrSwapchain>(static_cast<std::uintptr_t>(0x998));
        refused(view, untracked, "a target that is not tracked");
        const XrSwapchain multisampled = harness.Source(DXGI_FORMAT_R8G8B8A8_UNORM, 32, 32, 1, 4);
        refused(Harness::View(multisampled, DXGI_FORMAT_R8G8B8A8_UNORM, 32, 32, 1, 0, rect, 4), target,
                "a multisampled image");
        Expect(gpu.Process(view, target, color, error), api + ": after the refusals a view is still processed: " + error);
        Expect(gpu.EndProcess(error) && target.Release(harness.calls), "The pass ends: " + error);
        Reference reference{width, height, PatternImage(width, height, 0), false};
        Expect(WorstDifference(harness.Read(target, 4), reference, color, rect) <= 1.0f,
               api + ": and its image is right");
        // A pass with nothing drawn.
        Expect(gpu.BeginProcess(error) && gpu.EndProcess(error), api + ": a pass that draws nothing ends: " + error);
        target.Destroy(harness.calls, &gpu);
    }

    // A rectangle smaller than the target (a game that lowered its render
    // size): drawn into the target's top-left corner, the rest of the image
    // left as it was, and nothing of the source outside the rectangle read.
    {
        const XrSwapchain source = harness.Source(DXGI_FORMAT_R8G8B8A8_UNORM, width, height, 1);
        Reference reference{width, height, PatternImage(width, height, 3), false};
        rig.Fill(harness.SourceImage(source), DXGI_FORMAT_R8G8B8A8_UNORM, 0, reference.source.data(), 4);
        const XrRect2Di large{{10, 6}, {70, 50}};
        const SubmittedView large_view = Harness::View(source, DXGI_FORMAT_R8G8B8A8_UNORM, width, height, 1, 0, large);
        LayerSwapchainTarget target;
        const int creates = harness.fake.creates;
        // Both images of the target's swapchain hold the large rectangle.
        harness.Run(large_view, target, color);
        harness.Run(large_view, target, color);
        Expect(harness.fake.creates == creates + 1 && target.width == 70 && target.height == 50, "The target is made");
        const std::vector<std::uint8_t> before = harness.Read(target, 4);
        for (const XrRect2Di& part : {XrRect2Di{{31, 17}, {40, 28}}, XrRect2Di{{0, 0}, {69, 49}},
                                      XrRect2Di{{90, 60}, {6, 4}}, XrRect2Di{{20, 10}, {70, 1}}}) {
            const SubmittedView part_view =
                Harness::View(source, DXGI_FORMAT_R8G8B8A8_UNORM, width, height, 1, 0, part);
            for (int image = 0; image < 2; ++image) {
                // What the image this pass gets (the swapchain's other one) holds.
                LayerSwapchainTarget next = target;
                next.image_index = (target.image_index + 1) % target.image_count;
                const std::vector<std::uint8_t> was = harness.Read(next, 4);
                const std::vector<std::uint8_t> out = harness.Run(part_view, target, both);
                Expect(harness.fake.creates == creates + 1 && target.width == 70 && target.height == 50,
                       api + ": a smaller rectangle keeps the target");
                const float worst = WorstDifference(out, reference, both, part);
                Expect(worst <= 1.5f, api + ": a smaller rectangle is processed into the target's corner (worst " +
                                          std::to_string(worst) + ")");
                const std::vector<std::uint8_t> whole = harness.Read(target, 4);
                bool untouched = true;
                for (int y = 0; y < 50 && untouched; ++y) {
                    for (int x = 0; x < 70 && untouched; ++x) {
                        if (x < part.extent.width && y < part.extent.height) continue;
                        untouched = std::memcmp(&whole[(static_cast<std::size_t>(y) * 70 + x) * 4],
                                                &was[(static_cast<std::size_t>(y) * 70 + x) * 4], 4) == 0;
                    }
                }
                Expect(untouched, api + ": the rest of a larger target is left as it was");
            }
        }
        // And the large rectangle again, in the same target.
        const std::vector<std::uint8_t> again = harness.Run(large_view, target, color);
        Expect(harness.fake.creates == creates + 1 && WorstDifference(again, reference, color, large) <= 1.0f &&
                   again.size() == before.size(),
               api + ": the larger rectangle is processed again without a new target");
        target.Destroy(harness.calls, &gpu);
    }

    // Both eyes of a double-wide image in one pass, frame after frame without
    // waiting for the GPU, then the swapchains destroyed right behind a pass.
    {
        const XrSwapchain source = harness.Source(DXGI_FORMAT_R8G8B8A8_UNORM, width, height, 1);
        Reference reference{width, height, PatternImage(width, height, 5), false};
        rig.Fill(harness.SourceImage(source), DXGI_FORMAT_R8G8B8A8_UNORM, 0, reference.source.data(), 4);
        const XrRect2Di rects[2] = {{{0, 0}, {48, 64}}, {{48, 0}, {48, 64}}};
        LayerSwapchainTarget targets[2];
        int passes = 0, busy = 0;
        for (int frame = 0; frame < 24; ++frame) {
            for (int eye = 0; eye < 2; ++eye) {
                Expect(targets[eye].Ensure(harness.calls, gpu, 48, 64, DXGI_FORMAT_R8G8B8A8_UNORM, error) &&
                           targets[eye].Acquire(harness.calls, error),
                       "An eye's target is ready: " + error);
            }
            if (!gpu.BeginProcess(error)) {
                // Only for a GPU that fell frames behind: the frame goes unprocessed.
                Expect(error.find("has not finished") != std::string::npos, api + ": a pass begins: " + error);
                ++busy;
            } else {
                for (int eye = 0; eye < 2; ++eye) {
                    SubmittedView view = Harness::View(source, DXGI_FORMAT_R8G8B8A8_UNORM, width, height, 1, 0, rects[eye]);
                    view.view_index = static_cast<std::uint32_t>(eye);
                    Expect(gpu.Process(view, targets[eye], both, error), "An eye is processed: " + error);
                }
                Expect(gpu.EndProcess(error), "The pass ends: " + error);
                ++passes;
            }
            for (LayerSwapchainTarget& target : targets) Expect(target.Release(harness.calls), "An eye's target is released");
        }
        Expect(passes >= 8, api + ": frames are processed back to back without waiting (" + std::to_string(passes) +
                                " of 24, " + std::to_string(busy) + " behind)");
        Expect(harness.fake.swapchains.size() >= 3 && targets[0].swapchain != targets[1].swapchain,
               api + ": each eye has its own target");
        rig.Idle();
        for (int eye = 0; eye < 2; ++eye) {
            Expect(targets[eye].Acquire(harness.calls, error) && gpu.BeginProcess(error), "The last pass begins: " + error);
            SubmittedView view = Harness::View(source, DXGI_FORMAT_R8G8B8A8_UNORM, width, height, 1, 0, rects[eye]);
            Expect(gpu.Process(view, targets[eye], both, error) && gpu.EndProcess(error) &&
                       targets[eye].Release(harness.calls),
                   "The last pass ends: " + error);
            Expect(WorstDifference(harness.Read(targets[eye], 4), reference, both, rects[eye]) <= 1.5f,
                   api + ": each eye of a double-wide image is its own rectangle");
        }
        // Destroyed right behind a pass the GPU may not have run.
        Expect(targets[0].Acquire(harness.calls, error) && gpu.BeginProcess(error), "A pass begins: " + error);
        Expect(gpu.Process(Harness::View(source, DXGI_FORMAT_R8G8B8A8_UNORM, width, height, 1, 0, rects[0]), targets[0],
                           both, error) &&
                   gpu.EndProcess(error) && targets[0].Release(harness.calls),
               "A pass ends: " + error);
        targets[0].Destroy(harness.calls, &gpu);
        targets[1].Destroy(harness.calls, &gpu);
        gpu.Forget(source);
        harness.fake.swapchains.erase(source);
        rig.ReleaseImages();
        Expect(!gpu.Tracked(source), api + ": swapchains destroyed behind a pass are let go");
    }
}

// ---- Direct3D 11 ----

struct D3D11Rig final : Rig {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    std::vector<ComPtr<ID3D11Texture2D>> images;

    SubmittedImageApi Api() const override { return SubmittedImageApi::kD3D11; }
    void* Image(std::int64_t format, std::uint32_t width, std::uint32_t height, std::uint32_t slices,
                std::uint32_t samples, bool readable) override {
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = width;
        desc.Height = height;
        desc.MipLevels = 1;
        desc.ArraySize = slices;
        desc.Format = static_cast<DXGI_FORMAT>(Typeless(format));
        desc.SampleDesc.Count = samples;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_RENDER_TARGET | (readable ? D3D11_BIND_SHADER_RESOURCE : 0);
        ComPtr<ID3D11Texture2D> texture;
        Expect(SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &texture)), "A Direct3D 11 texture is created");
        images.push_back(texture);
        return texture.Get();
    }
    void Fill(void* image, std::int64_t, std::uint32_t slice, const void* data, std::uint32_t bytes_per_texel) override {
        auto* texture = static_cast<ID3D11Texture2D*>(image);
        D3D11_TEXTURE2D_DESC desc{};
        texture->GetDesc(&desc);
        context->UpdateSubresource(texture, D3D11CalcSubresource(0, slice, 1), nullptr, data,
                                   desc.Width * bytes_per_texel, 0);
    }
    void ReleaseImages() override { images.clear(); }
    void Idle() override { context->Flush(); }
};

// The game's context state the pass must leave as it found it.
struct ContextState {
    ComPtr<ID3D11RenderTargetView> target;
    ComPtr<ID3D11DepthStencilView> depth;
    ComPtr<ID3D11VertexShader> vertex_shader;
    ComPtr<ID3D11PixelShader> pixel_shader;
    ComPtr<ID3D11GeometryShader> geometry_shader;
    ComPtr<ID3D11HullShader> hull_shader;
    ComPtr<ID3D11DomainShader> domain_shader;
    ComPtr<ID3D11Buffer> vertex_buffer;
    UINT vertex_stride{0};
    UINT vertex_offset{0};
    ComPtr<ID3D11Buffer> index_buffer;
    DXGI_FORMAT index_format{DXGI_FORMAT_UNKNOWN};
    UINT index_offset{0};
    D3D11_RECT scissor{};
    UINT scissors{1};
    ComPtr<ID3D11InputLayout> layout;
    ComPtr<ID3D11ShaderResourceView> resource;
    ComPtr<ID3D11Buffer> constants;
    ComPtr<ID3D11BlendState> blend;
    ComPtr<ID3D11DepthStencilState> depth_state;
    ComPtr<ID3D11RasterizerState> rasterizer;
    float blend_factor[4]{};
    UINT sample_mask{0};
    UINT stencil_ref{0};
    D3D11_VIEWPORT viewport{};
    UINT viewports{1};
    D3D11_PRIMITIVE_TOPOLOGY topology{};

    static ContextState Read(ID3D11DeviceContext* context) {
        ContextState state;
        context->OMGetRenderTargets(1, &state.target, &state.depth);
        context->VSGetShader(&state.vertex_shader, nullptr, nullptr);
        context->PSGetShader(&state.pixel_shader, nullptr, nullptr);
        context->GSGetShader(&state.geometry_shader, nullptr, nullptr);
        context->HSGetShader(&state.hull_shader, nullptr, nullptr);
        context->DSGetShader(&state.domain_shader, nullptr, nullptr);
        context->IAGetVertexBuffers(0, 1, &state.vertex_buffer, &state.vertex_stride, &state.vertex_offset);
        context->IAGetIndexBuffer(&state.index_buffer, &state.index_format, &state.index_offset);
        context->RSGetScissorRects(&state.scissors, &state.scissor);
        context->IAGetInputLayout(&state.layout);
        context->PSGetShaderResources(0, 1, &state.resource);
        context->PSGetConstantBuffers(0, 1, &state.constants);
        context->OMGetBlendState(&state.blend, state.blend_factor, &state.sample_mask);
        context->OMGetDepthStencilState(&state.depth_state, &state.stencil_ref);
        context->RSGetState(&state.rasterizer);
        context->RSGetViewports(&state.viewports, &state.viewport);
        context->IAGetPrimitiveTopology(&state.topology);
        return state;
    }
    bool Same(const ContextState& other) const {
        return target == other.target && depth == other.depth && vertex_shader == other.vertex_shader &&
               pixel_shader == other.pixel_shader && geometry_shader == other.geometry_shader &&
               hull_shader == other.hull_shader && domain_shader == other.domain_shader &&
               vertex_buffer == other.vertex_buffer && vertex_stride == other.vertex_stride &&
               vertex_offset == other.vertex_offset && index_buffer == other.index_buffer &&
               index_format == other.index_format && index_offset == other.index_offset &&
               scissors == other.scissors && std::memcmp(&scissor, &other.scissor, sizeof(scissor)) == 0 &&
               layout == other.layout && resource == other.resource &&
               constants == other.constants && blend == other.blend && depth_state == other.depth_state &&
               rasterizer == other.rasterizer && std::memcmp(blend_factor, other.blend_factor, sizeof(blend_factor)) == 0 &&
               sample_mask == other.sample_mask && stencil_ref == other.stencil_ref && viewports == other.viewports &&
               std::memcmp(&viewport, &other.viewport, sizeof(viewport)) == 0 && topology == other.topology;
    }
};

void D3D11StateTests(D3D11Rig& rig, SubmittedImageGpu& gpu, const std::string& how) {
    Harness harness(rig, gpu);
    ID3D11Device* device = rig.device.Get();
    ID3D11DeviceContext* context = rig.context.Get();
    // A game's state: everything the pass sets, set to something of the game's.
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = 16;
    desc.Height = 16;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    ComPtr<ID3D11Texture2D> game_target, game_texture;
    ComPtr<ID3D11RenderTargetView> game_view;
    ComPtr<ID3D11ShaderResourceView> game_resource;
    Expect(SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &game_target)) &&
               SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &game_texture)) &&
               SUCCEEDED(device->CreateRenderTargetView(game_target.Get(), nullptr, &game_view)) &&
               SUCCEEDED(device->CreateShaderResourceView(game_texture.Get(), nullptr, &game_resource)),
           "The game's own views are created");
    D3D11_BUFFER_DESC buffer_desc{};
    buffer_desc.ByteWidth = 64;
    buffer_desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    ComPtr<ID3D11Buffer> game_constants;
    D3D11_BLEND_DESC blend_desc{};
    blend_desc.RenderTarget[0].BlendEnable = TRUE;
    blend_desc.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
    blend_desc.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    blend_desc.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    blend_desc.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    blend_desc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO;
    blend_desc.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    blend_desc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED;
    ComPtr<ID3D11BlendState> game_blend;
    D3D11_DEPTH_STENCIL_DESC depth_desc{};
    depth_desc.DepthEnable = TRUE;
    depth_desc.DepthFunc = D3D11_COMPARISON_NEVER;
    ComPtr<ID3D11DepthStencilState> game_depth;
    D3D11_RASTERIZER_DESC raster_desc{};
    raster_desc.FillMode = D3D11_FILL_SOLID;
    raster_desc.CullMode = D3D11_CULL_FRONT;
    raster_desc.ScissorEnable = TRUE;
    ComPtr<ID3D11RasterizerState> game_rasterizer;
    Expect(SUCCEEDED(device->CreateBuffer(&buffer_desc, nullptr, &game_constants)) &&
               SUCCEEDED(device->CreateBlendState(&blend_desc, &game_blend)) &&
               SUCCEEDED(device->CreateDepthStencilState(&depth_desc, &game_depth)) &&
               SUCCEEDED(device->CreateRasterizerState(&raster_desc, &game_rasterizer)),
           "The game's own state objects are created");
    ID3D11RenderTargetView* targets[] = {game_view.Get()};
    context->OMSetRenderTargets(1, targets, nullptr);
    const float factor[4] = {0.1f, 0.2f, 0.3f, 0.4f};
    context->OMSetBlendState(game_blend.Get(), factor, 0x0f0f0f0f);
    context->OMSetDepthStencilState(game_depth.Get(), 7);
    context->RSSetState(game_rasterizer.Get());
    const D3D11_VIEWPORT viewport{1.0f, 2.0f, 9.0f, 7.0f, 0.25f, 0.75f};
    context->RSSetViewports(1, &viewport);
    const D3D11_RECT scissor{0, 0, 1, 1}; // would cut the pass's draw to one texel
    context->RSSetScissorRects(1, &scissor);
    ID3D11ShaderResourceView* resources[] = {game_resource.Get()};
    context->PSSetShaderResources(0, 1, resources);
    ID3D11Buffer* buffers[] = {game_constants.Get()};
    context->PSSetConstantBuffers(0, 1, buffers);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_LINELIST);
    // The stages between the vertex and the pixel shader, left bound by the
    // game: a geometry shader that emits nothing, and a hull and a domain
    // shader, with which a triangle list draws nothing. And its vertex and
    // index buffers.
    const char* stages = R"(
struct V { float4 p : SV_Position; };
struct C { float edges[3] : SV_TessFactor; float inside : SV_InsideTessFactor; };
C Constants(InputPatch<V, 3> patch) { C c; c.edges[0] = c.edges[1] = c.edges[2] = 1; c.inside = 1; return c; }
[domain("tri")] [partitioning("integer")] [outputtopology("triangle_cw")] [outputcontrolpoints(3)]
[patchconstantfunc("Constants")]
V HSMain(InputPatch<V, 3> patch, uint id : SV_OutputControlPointID) { return patch[id]; }
[domain("tri")]
V DSMain(C c, float3 at : SV_DomainLocation, const OutputPatch<V, 3> patch) {
    V v; v.p = patch[0].p * at.x + patch[1].p * at.y + patch[2].p * at.z; return v;
}
[maxvertexcount(3)]
void GSMain(triangle V input[3], inout TriangleStream<V> stream) {}
)";
    const auto compile = [&](const char* entry, const char* profile) {
        ComPtr<ID3DBlob> code, errors;
        const HRESULT result = D3DCompile(stages, std::strlen(stages), nullptr, nullptr, nullptr, entry, profile, 0, 0,
                                          &code, &errors);
        Expect(SUCCEEDED(result), std::string("The game's ") + entry + " compiles: " +
                                      (errors ? static_cast<const char*>(errors->GetBufferPointer()) : ""));
        return code;
    };
    const ComPtr<ID3DBlob> gs_code = compile("GSMain", "gs_5_0");
    const ComPtr<ID3DBlob> hs_code = compile("HSMain", "hs_5_0");
    const ComPtr<ID3DBlob> ds_code = compile("DSMain", "ds_5_0");
    ComPtr<ID3D11GeometryShader> game_geometry;
    ComPtr<ID3D11HullShader> game_hull;
    ComPtr<ID3D11DomainShader> game_domain;
    Expect(SUCCEEDED(device->CreateGeometryShader(gs_code->GetBufferPointer(), gs_code->GetBufferSize(), nullptr,
                                                  &game_geometry)) &&
               SUCCEEDED(device->CreateHullShader(hs_code->GetBufferPointer(), hs_code->GetBufferSize(), nullptr,
                                                  &game_hull)) &&
               SUCCEEDED(device->CreateDomainShader(ds_code->GetBufferPointer(), ds_code->GetBufferSize(), nullptr,
                                                    &game_domain)),
           "The game's geometry, hull and domain shaders are created");
    context->GSSetShader(game_geometry.Get(), nullptr, 0);
    context->HSSetShader(game_hull.Get(), nullptr, 0);
    context->DSSetShader(game_domain.Get(), nullptr, 0);
    D3D11_BUFFER_DESC vertex_desc{};
    vertex_desc.ByteWidth = 96;
    vertex_desc.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    D3D11_BUFFER_DESC index_desc{};
    index_desc.ByteWidth = 48;
    index_desc.BindFlags = D3D11_BIND_INDEX_BUFFER;
    ComPtr<ID3D11Buffer> game_vertices, game_indices;
    Expect(SUCCEEDED(device->CreateBuffer(&vertex_desc, nullptr, &game_vertices)) &&
               SUCCEEDED(device->CreateBuffer(&index_desc, nullptr, &game_indices)),
           "The game's vertex and index buffers are created");
    ID3D11Buffer* vertex_buffers[] = {game_vertices.Get()};
    const UINT stride = 12, offset = 24;
    context->IASetVertexBuffers(0, 1, vertex_buffers, &stride, &offset);
    context->IASetIndexBuffer(game_indices.Get(), DXGI_FORMAT_R16_UINT, 6);
    const ContextState before = ContextState::Read(context);
    Expect(before.target == game_view && before.blend == game_blend && before.resource == game_resource &&
               before.geometry_shader == game_geometry && before.hull_shader == game_hull &&
               before.domain_shader == game_domain && before.vertex_buffer == game_vertices &&
               before.vertex_stride == 12 && before.vertex_offset == 24 && before.index_buffer == game_indices &&
               before.index_format == DXGI_FORMAT_R16_UINT && before.index_offset == 6 && before.scissors == 1 &&
               before.scissor.right == 1,
           "The game's state is set");

    const std::uint32_t width = 40, height = 24;
    const XrSwapchain source = harness.Source(DXGI_FORMAT_R8G8B8A8_UNORM, width, height, 1);
    Reference reference{width, height, PatternImage(width, height, 0), false};
    rig.Fill(harness.SourceImage(source), DXGI_FORMAT_R8G8B8A8_UNORM, 0, reference.source.data(), 4);
    const auto predicate = test_d3d11::BindOcclusionPredicate(device, context, FALSE);
    PostFxConstants constants;
    constants.sharpness = 0.6f;
    constants.gain[2] = 1.2f;
    const XrRect2Di rect{{0, 0}, {static_cast<int>(width), static_cast<int>(height)}};
    LayerSwapchainTarget target;
    const std::vector<std::uint8_t> out =
        harness.Run(Harness::View(source, DXGI_FORMAT_R8G8B8A8_UNORM, width, height, 1, 0, rect), target, constants);
    Expect(test_d3d11::CheckAndClearPredicate(context, predicate.Get(), FALSE),
           "Direct3D 11 (" + how + "): processing and readback restore the game's predicate");
    Expect(WorstDifference(out, reference, constants, rect) <= 1.5f,
           "Direct3D 11 (" + how + "): the pass draws every texel whatever the game's blend, depth, cull and scissor "
                                   "state, and its geometry, hull and domain shaders");
    const ContextState after = ContextState::Read(context);
    Expect(after.Same(before), "Direct3D 11 (" + how + "): the game's context state is as it was after the pass");
    D3D11_RECT scissor_after{};
    UINT scissors = 1;
    context->RSGetScissorRects(&scissors, &scissor_after);
    Expect(scissors == 1 && scissor_after.right == 1 && scissor_after.bottom == 1,
           "Direct3D 11 (" + how + "): the game's scissor rectangle is as it was");
    // A pass that begins and draws nothing leaves it too.
    std::string error;
    Expect(gpu.BeginProcess(error) && gpu.EndProcess(error) && ContextState::Read(context).Same(before),
           "Direct3D 11 (" + how + "): a pass that draws nothing leaves the state as well");
    target.Destroy(harness.calls, &gpu);
    context->ClearState();
    rig.ReleaseImages();
}

int D3D11Tests() {
    D3D11Rig rig;
    const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
    Expect(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, &level, 1, D3D11_SDK_VERSION,
                                       &rig.device, nullptr, &rig.context)),
           "A Direct3D 11 WARP device is created");
    XrGraphicsBindingD3D11KHR binding{XR_TYPE_GRAPHICS_BINDING_D3D11_KHR};
    binding.device = rig.device.Get();
    std::string error;
    std::unique_ptr<SubmittedImageGpu> gpu = CreateSubmittedImageGpu(&binding, error);
    Expect(gpu && gpu->Api() == SubmittedImageApi::kD3D11 && gpu->SupportsProcess() &&
               gpu->PreferredProcessUsage() == XR_SWAPCHAIN_USAGE_SAMPLED_BIT && gpu->RequiredSourceUsage() == 0,
           "The Direct3D 11 backend processes, and reads a sampled image directly: " + error);
    PassTests(rig, *gpu, "Direct3D 11");

    // A source the runtime made without shader-resource binding is copied first.
    {
        Harness harness(rig, *gpu);
        const std::uint32_t width = 64, height = 48;
        const XrSwapchain source = harness.Source(DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, width, height, 2, 1, false);
        Reference reference{width, height, PatternImage(width, height, 7), true};
        rig.Fill(harness.SourceImage(source), DXGI_FORMAT_R8G8B8A8_UNORM, 1, reference.source.data(), 4);
        PostFxConstants constants;
        constants.sharpness = 1.0f;
        constants.saturation = 0.4f;
        LayerSwapchainTarget targets[2];
        const XrRect2Di rects[2] = {{{3, 5}, {30, 40}}, {{33, 5}, {30, 40}}};
        for (int eye = 0; eye < 2; ++eye) {
            Expect(targets[eye].Ensure(harness.calls, *gpu, 30, 40, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, error) &&
                       targets[eye].Acquire(harness.calls, error),
                   "An eye's target is ready: " + error);
        }
        Expect(gpu->BeginProcess(error), "The pass begins: " + error);
        for (int eye = 0; eye < 2; ++eye) {
            SubmittedView view = Harness::View(source, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, width, height, 2, 1, rects[eye]);
            view.view_index = static_cast<std::uint32_t>(eye);
            Expect(gpu->Process(view, targets[eye], constants, error), "An unreadable source is processed: " + error);
        }
        Expect(gpu->EndProcess(error), "The pass ends");
        for (int eye = 0; eye < 2; ++eye) {
            Expect(targets[eye].Release(harness.calls), "The target is released");
            const float worst = WorstDifference(harness.Read(targets[eye], 4), reference, constants, rects[eye]);
            Expect(worst <= 2.0f, "Direct3D 11: a source without shader-resource binding is copied and processed, "
                                  "each eye from its own copy (worst " + std::to_string(worst) + ")");
            targets[eye].Destroy(harness.calls, gpu.get());
        }
        gpu->Forget(source);
        rig.ReleaseImages();
    }

    D3D11StateTests(rig, *gpu, "context state");
    gpu->Reset();
    gpu.reset();

    // Without ID3D11DeviceContext1's context states the pass saves and
    // restores what it sets.
    gpu = CreateSubmittedImageD3D11(rig.device.Get(), false);
    Expect(gpu != nullptr, "A backend without context states is made");
    D3D11StateTests(rig, *gpu, "saved state");
    {
        Harness harness(rig, *gpu);
        const XrSwapchain source = harness.Source(DXGI_FORMAT_R8G8B8A8_UNORM, 16, 16, 1);
        ComPtr<ID3D11Texture2D> held = static_cast<ID3D11Texture2D*>(harness.SourceImage(source));
        LayerSwapchainTarget target;
        PostFxConstants constants;
        constants.contrast = 1.2f;
        harness.Run(Harness::View(source, DXGI_FORMAT_R8G8B8A8_UNORM, 16, 16, 1, 0, {{0, 0}, {16, 16}}), target, constants);
        target.Destroy(harness.calls, gpu.get());
        gpu->Reset();
        gpu.reset();
        rig.context->ClearState();
        rig.context->Flush();
        rig.ReleaseImages();
        Expect(held.Reset() == 0, "Nothing of a swapchain's images is held after the teardown");
    }
    std::cout << "Direct3D 11 (WARP) post-processing: " << checks << " checks passed\n";
    return 0;
}

// ---- Direct3D 12 ----

struct D3D12Rig final : Rig {
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12Fence> fence;
    std::uint64_t serial{0};
    std::vector<ComPtr<ID3D12Resource>> images;

    SubmittedImageApi Api() const override { return SubmittedImageApi::kD3D12; }

    void Execute(const std::function<void(ID3D12GraphicsCommandList*)>& record) {
        ComPtr<ID3D12CommandAllocator> allocator;
        ComPtr<ID3D12GraphicsCommandList> commands;
        Expect(SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) &&
                   SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
                                                       IID_PPV_ARGS(&commands))),
               "The test's command list is created");
        record(commands.Get());
        Expect(SUCCEEDED(commands->Close()), "The test's command list closes");
        ID3D12CommandList* lists[] = {commands.Get()};
        queue->ExecuteCommandLists(1, lists);
        Wait();
    }
    void Wait() {
        Expect(SUCCEEDED(queue->Signal(fence.Get(), ++serial)), "The test's fence is signalled");
        const HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        Expect(event && SUCCEEDED(fence->SetEventOnCompletion(serial, event)) &&
                   WaitForSingleObject(event, 30000) == WAIT_OBJECT_0,
               "The test's GPU work finishes");
        CloseHandle(event);
    }

    // In RENDER_TARGET, as a released swapchain image rests.
    void* Image(std::int64_t format, std::uint32_t width, std::uint32_t height, std::uint32_t slices,
                std::uint32_t samples, bool) override {
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = width;
        desc.Height = height;
        desc.DepthOrArraySize = static_cast<UINT16>(slices);
        desc.MipLevels = 1;
        desc.Format = static_cast<DXGI_FORMAT>(Typeless(format));
        desc.SampleDesc.Count = samples;
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        ComPtr<ID3D12Resource> texture;
        Expect(SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                                         D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                                         IID_PPV_ARGS(&texture))),
               "A Direct3D 12 texture is created");
        images.push_back(texture);
        return texture.Get();
    }
    void Fill(void* image, std::int64_t typed_format, std::uint32_t slice, const void* data,
              std::uint32_t bytes_per_texel) override {
        auto* texture = static_cast<ID3D12Resource*>(image);
        const D3D12_RESOURCE_DESC desc = texture->GetDesc();
        D3D12_RESOURCE_DESC one = desc;
        one.DepthOrArraySize = 1;
        one.Format = static_cast<DXGI_FORMAT>(typed_format);
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
        UINT64 total = 0;
        device->GetCopyableFootprints(&one, 0, 1, 0, &footprint, nullptr, nullptr, &total);
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC buffer{};
        buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        buffer.Width = total;
        buffer.Height = 1;
        buffer.DepthOrArraySize = 1;
        buffer.MipLevels = 1;
        buffer.SampleDesc.Count = 1;
        buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ComPtr<ID3D12Resource> upload;
        Expect(SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer,
                                                         D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                         IID_PPV_ARGS(&upload))),
               "The test's upload buffer is created");
        std::uint8_t* mapped = nullptr;
        Expect(SUCCEEDED(upload->Map(0, nullptr, reinterpret_cast<void**>(&mapped))), "The upload buffer maps");
        const std::size_t row = static_cast<std::size_t>(desc.Width) * bytes_per_texel;
        for (std::uint32_t y = 0; y < desc.Height; ++y) {
            std::memcpy(mapped + static_cast<std::size_t>(y) * footprint.Footprint.RowPitch,
                        static_cast<const std::uint8_t*>(data) + y * row, row);
        }
        upload->Unmap(0, nullptr);
        footprint.Footprint.Format = desc.Format;
        Execute([&](ID3D12GraphicsCommandList* commands) {
            D3D12_RESOURCE_BARRIER barrier{};
            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barrier.Transition = {texture, slice, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_DEST};
            commands->ResourceBarrier(1, &barrier);
            D3D12_TEXTURE_COPY_LOCATION to{};
            to.pResource = texture;
            to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            to.SubresourceIndex = slice;
            D3D12_TEXTURE_COPY_LOCATION from{};
            from.pResource = upload.Get();
            from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            from.PlacedFootprint = footprint;
            commands->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
            std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
            commands->ResourceBarrier(1, &barrier);
        });
    }
    void ReleaseImages() override {
        Wait();
        images.clear();
    }
    void Idle() override { Wait(); }
};

int D3D12Tests() {
    D3D12Rig rig;
    // With the debug layer where it is installed, the pass's resource states
    // and descriptors are checked as well.
    bool debug_layer = false;
    {
        ComPtr<ID3D12Debug> debug;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug)))) {
            debug->EnableDebugLayer();
            debug_layer = true;
        }
    }
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter> warp;
    Expect(SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) && SUCCEEDED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp))),
           "The WARP adapter is found");
    Expect(SUCCEEDED(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&rig.device))),
           "A Direct3D 12 WARP device is created");
    ComPtr<ID3D12InfoQueue> messages;
    if (debug_layer && FAILED(rig.device.As(&messages))) debug_layer = false;
    D3D12_COMMAND_QUEUE_DESC queue{};
    Expect(SUCCEEDED(rig.device->CreateCommandQueue(&queue, IID_PPV_ARGS(&rig.queue))) &&
               SUCCEEDED(rig.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&rig.fence))),
           "The session's queue is created");
    XrGraphicsBindingD3D12KHR binding{XR_TYPE_GRAPHICS_BINDING_D3D12_KHR};
    binding.device = rig.device.Get();
    binding.queue = rig.queue.Get();
    std::string error;
    std::unique_ptr<SubmittedImageGpu> gpu = CreateSubmittedImageGpu(&binding, error);
    Expect(gpu && gpu->Api() == SubmittedImageApi::kD3D12 && gpu->SupportsProcess() &&
               gpu->PreferredProcessUsage() == 0 && gpu->RequiredSourceUsage() == 0,
           "The Direct3D 12 backend processes, with no usage of its own: " + error);
    PassTests(rig, *gpu, "Direct3D 12");

    // Teardown right behind a pass: waits for the GPU, then holds nothing.
    {
        Harness harness(rig, *gpu);
        const XrSwapchain source = harness.Source(DXGI_FORMAT_R8G8B8A8_UNORM, 32, 32, 1);
        ComPtr<ID3D12Resource> held = static_cast<ID3D12Resource*>(harness.SourceImage(source));
        LayerSwapchainTarget target;
        PostFxConstants constants;
        constants.sharpness = 0.5f;
        Expect(target.Ensure(harness.calls, *gpu, 32, 32, DXGI_FORMAT_R8G8B8A8_UNORM, error) &&
                   target.Acquire(harness.calls, error) && gpu->BeginProcess(error) &&
                   gpu->Process(Harness::View(source, DXGI_FORMAT_R8G8B8A8_UNORM, 32, 32, 1, 0, {{0, 0}, {32, 32}}), target,
                                constants, error) &&
                   gpu->EndProcess(error) && target.Release(harness.calls),
               "A last pass runs: " + error);
        gpu->Reset();
        Expect(!gpu->Tracked(source) && !gpu->Tracked(target.swapchain), "A reset forgets everything");
        Expect(gpu->BeginProcess(error) && gpu->EndProcess(error), "The pass is set up again after a reset: " + error);
        gpu.reset();
        rig.ReleaseImages();
        Expect(held.Reset() == 0, "Nothing of a swapchain's images is held after the teardown");
    }
    if (debug_layer) {
        std::string reported;
        const UINT64 count = messages->GetNumStoredMessages();
        int problems = 0;
        for (UINT64 i = 0; i < count; ++i) {
            SIZE_T size = 0;
            messages->GetMessage(i, nullptr, &size);
            std::vector<char> storage(size);
            auto* message = reinterpret_cast<D3D12_MESSAGE*>(storage.data());
            if (FAILED(messages->GetMessage(i, message, &size))) continue;
            if (message->Severity <= D3D12_MESSAGE_SEVERITY_ERROR) {
                ++problems;
                if (reported.size() < 2000) reported += std::string("\n  ") + message->pDescription;
            }
        }
        Expect(problems == 0, "The Direct3D 12 debug layer reports no error (states, descriptors, lifetimes):" + reported);
    }
    std::cout << "Direct3D 12 (WARP) post-processing: " << checks << " checks passed"
              << (debug_layer ? " (debug layer on)" : " (debug layer not installed)") << '\n';
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    const std::string mode = argc > 1 ? argv[1] : "";
    if (mode == "d3d11") return D3D11Tests();
    if (mode == "d3d12") return D3D12Tests();
    if (!mode.empty()) {
        std::cerr << "Unknown mode " << mode << '\n';
        return 2;
    }
    TestConstants();
    TestReference();
    TestTarget();
    std::cout << "Sharpening & Color (CPU): " << checks << " checks passed\n";
    return 0;
}
