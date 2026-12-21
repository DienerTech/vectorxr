#include "depthxr/image_postfx.h"

#include <algorithm>
#include <cmath>

namespace depthxr {
namespace {

double Percent(double value) {
    return std::isfinite(value) ? std::clamp(value, 0.0, 100.0) : 50.0;
}

bool Near(float value, float neutral) {
    return std::fabs(value - neutral) < 1e-4f;
}

} // namespace

PostFxConstants MakePostFxConstants(const ImageSettings& settings) {
    PostFxConstants constants;
    constants.sharpness =
        static_cast<float>((std::isfinite(settings.sharpness) ? std::clamp(settings.sharpness, 0.0, 100.0) : 0.0) /
                           100.0);
    constants.brightness = static_cast<float>((Percent(settings.brightness) - 50.0) / 200.0);
    constants.contrast = static_cast<float>(std::pow(2.0, (Percent(settings.contrast) - 50.0) / 50.0));
    constants.saturation = static_cast<float>(Percent(settings.saturation) / 50.0);
    constants.gain[0] = static_cast<float>(0.5 + Percent(settings.gain_red) / 100.0);
    constants.gain[1] = static_cast<float>(0.5 + Percent(settings.gain_green) / 100.0);
    constants.gain[2] = static_cast<float>(0.5 + Percent(settings.gain_blue) / 100.0);
    return constants;
}

bool PostFxHasColor(const PostFxConstants& constants) {
    return !(Near(constants.brightness, 0.0f) && Near(constants.contrast, 1.0f) && Near(constants.saturation, 1.0f) &&
             Near(constants.gain[0], 1.0f) && Near(constants.gain[1], 1.0f) && Near(constants.gain[2], 1.0f));
}

bool PostFxHasSharpening(const PostFxConstants& constants) {
    return constants.sharpness > 1e-4f;
}

bool PostFxIsNeutral(const PostFxConstants& constants) {
    return !PostFxHasColor(constants) && !PostFxHasSharpening(constants);
}

bool ImageSettingsAreNeutral(const ImageSettings& settings) {
    return PostFxIsNeutral(MakePostFxConstants(settings));
}

float PostFxSharpenPeak(float sharpness) {
    const float s = std::clamp(sharpness, 0.0f, 1.0f);
    return -s / (8.0f + (5.0f - 8.0f) * s);
}

PostFxShaderConstants PackPostFxConstants(const PostFxConstants& constants, std::int32_t x, std::int32_t y,
                                          std::int32_t width, std::int32_t height, bool linear_texels,
                                          std::int32_t target_x, std::int32_t target_y) {
    PostFxShaderConstants packed{};
    packed.target_offset[0] = target_x;
    packed.target_offset[1] = target_y;
    packed.source_offset[0] = x;
    packed.source_offset[1] = y;
    packed.source_last[0] = x + std::max(width, 1) - 1;
    packed.source_last[1] = y + std::max(height, 1) - 1;
    packed.gain[0] = constants.gain[0];
    packed.gain[1] = constants.gain[1];
    packed.gain[2] = constants.gain[2];
    packed.contrast = constants.contrast;
    packed.brightness = constants.brightness;
    packed.saturation = constants.saturation;
    const bool color = PostFxHasColor(constants);
    const bool sharpen = PostFxHasSharpening(constants);
    packed.sharpen_peak = sharpen ? PostFxSharpenPeak(constants.sharpness) : 0.0f;
    // The encode and decode are needed for the color math alone.
    packed.flags = (linear_texels && color ? kPostFxFlagLinear : 0u) | (color ? kPostFxFlagColor : 0u) |
                   (sharpen ? kPostFxFlagSharpen : 0u);
    return packed;
}

FrameGenColor MakeFrameGenColor(const PostFxConstants& constants) {
    FrameGenColor color;
    color.active = PostFxHasColor(constants);
    if (color.active) {
        std::copy(std::begin(constants.gain), std::end(constants.gain), std::begin(color.gain));
        color.contrast = constants.contrast;
        color.brightness = constants.brightness;
        color.saturation = constants.saturation;
    }
    if (PostFxHasSharpening(constants)) {
        color.sharpen_peak = PostFxSharpenPeak(constants.sharpness);
    }
    return color;
}

void PostFxApplyColor(const PostFxConstants& constants, float rgb[3]) {
    float c[3];
    for (int i = 0; i < 3; ++i) {
        c[i] = (rgb[i] * constants.gain[i] - 0.5f) * constants.contrast + 0.5f + constants.brightness;
    }
    const float luma = 0.2126f * c[0] + 0.7152f * c[1] + 0.0722f * c[2];
    for (int i = 0; i < 3; ++i) {
        rgb[i] = luma + (c[i] - luma) * constants.saturation;
    }
}

void PostFxApplySharpen(float sharpness, const float center[3], const float north[3], const float west[3],
                        const float east[3], const float south[3], float out[3]) {
    const float peak = PostFxSharpenPeak(sharpness);
    for (int i = 0; i < 3; ++i) {
        const float low = std::min({center[i], north[i], west[i], east[i], south[i]});
        const float high = std::max({center[i], north[i], west[i], east[i], south[i]});
        // How far the neighbourhood is from clipping at 0 or 1, relative to
        // its brightest value: none left, no sharpening.
        float amplitude = high > 0.0f ? std::clamp(std::min(low, 1.0f - high) / high, 0.0f, 1.0f) : 0.0f;
        amplitude = std::sqrt(amplitude);
        const float weight = amplitude * peak;
        out[i] = ((north[i] + west[i] + east[i] + south[i]) * weight + center[i]) / (1.0f + 4.0f * weight);
    }
}

float PostFxSrgbEncode(float linear) {
    const float magnitude = std::fabs(linear);
    const float encoded =
        magnitude <= 0.0031308f ? 12.92f * magnitude : 1.055f * std::pow(magnitude, 1.0f / 2.4f) - 0.055f;
    return linear < 0.0f ? -encoded : encoded;
}

float PostFxSrgbDecode(float encoded) {
    const float magnitude = std::fabs(encoded);
    const float linear = magnitude <= 0.04045f ? magnitude / 12.92f : std::pow((magnitude + 0.055f) / 1.055f, 2.4f);
    return encoded < 0.0f ? -linear : linear;
}

std::string_view ImageStateName(ImageState state) {
    switch (state) {
    case ImageState::kOff: return "off";
    case ImageState::kPending: return "pending";
    case ImageState::kActive: return "active";
    case ImageState::kFrameGen: return "framegen";
    case ImageState::kUnsupported: return "unsupported";
    case ImageState::kFailed: return "failed";
    }
    return "off";
}

std::string_view ImageSharpeningName(ImageSharpening sharpening) {
    switch (sharpening) {
    case ImageSharpening::kOff: return "off";
    case ImageSharpening::kPending: return "pending";
    case ImageSharpening::kOn: return "on";
    case ImageSharpening::kUnavailable: return "unavailable";
    }
    return "off";
}

ImageSharpening ImageSharpeningFor(ImageState state, bool asked, bool framegen_applies) {
    if (!asked) {
        return ImageSharpening::kOff;
    }
    switch (state) {
    case ImageState::kOff: return ImageSharpening::kOff;
    case ImageState::kPending: return ImageSharpening::kPending;
    case ImageState::kActive: return ImageSharpening::kOn;
    // Between Frame Generation's own frames (paused, standing by) the layer
    // composes and sharpens them: on again within a frame or two.
    case ImageState::kFrameGen: return framegen_applies ? ImageSharpening::kOn : ImageSharpening::kPending;
    case ImageState::kUnsupported:
    case ImageState::kFailed: return ImageSharpening::kUnavailable;
    }
    return ImageSharpening::kOff;
}

} // namespace depthxr
