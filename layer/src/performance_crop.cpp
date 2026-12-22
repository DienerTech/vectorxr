#include "depthxr/performance_crop.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <string>

namespace depthxr {
namespace {

double EdgeFraction(double percent) {
    if (!std::isfinite(percent)) {
        return 0.0;
    }
    return std::clamp(percent, 0.0, kCropMaxEdgePercent) / 100.0;
}

double ShiftAngle(double angle, double tangent_shift) {
    return std::atan(std::tan(angle) + tangent_shift);
}

} // namespace

CropFractions CropFractionsForEye(const CropSettings& settings, std::uint32_t eye_index) {
    CropFractions fractions;
    const double outer = EdgeFraction(settings.outer);
    const double inner = EdgeFraction(settings.inner);
    fractions.left = eye_index == 0 ? outer : inner;
    fractions.right = eye_index == 0 ? inner : outer;
    fractions.top = EdgeFraction(settings.top);
    fractions.bottom = EdgeFraction(settings.bottom);
    return fractions;
}

bool CropIsNeutral(const CropSettings& settings) {
    return EdgeFraction(settings.top) == 0.0 && EdgeFraction(settings.bottom) == 0.0 &&
           EdgeFraction(settings.outer) == 0.0 && EdgeFraction(settings.inner) == 0.0;
}

double CropRetainedWidth(const CropSettings& settings) {
    return 1.0 - EdgeFraction(settings.outer) - EdgeFraction(settings.inner);
}

double CropRetainedHeight(const CropSettings& settings) {
    return 1.0 - EdgeFraction(settings.top) - EdgeFraction(settings.bottom);
}

double CropRetainedPixels(const CropSettings& settings) {
    return CropRetainedWidth(settings) * CropRetainedHeight(settings);
}

ViewFov CropViewFov(const ViewFov& fov, const CropFractions& fractions) {
    const double left = std::tan(fov.angle_left);
    const double right = std::tan(fov.angle_right);
    const double up = std::tan(fov.angle_up);
    const double down = std::tan(fov.angle_down);
    const double horizontal_span = right - left;
    const double vertical_span = up - down;
    if (!std::isfinite(horizontal_span) || !std::isfinite(vertical_span) || horizontal_span <= 0.0 ||
        vertical_span <= 0.0) {
        return fov;
    }
    ViewFov cropped = fov;
    cropped.angle_left = ShiftAngle(fov.angle_left, fractions.left * horizontal_span);
    cropped.angle_right = ShiftAngle(fov.angle_right, -fractions.right * horizontal_span);
    cropped.angle_up = ShiftAngle(fov.angle_up, -fractions.top * vertical_span);
    cropped.angle_down = ShiftAngle(fov.angle_down, fractions.bottom * vertical_span);
    return cropped;
}

std::uint32_t CropRecommendedDimension(std::uint32_t recommended, double retained, std::uint32_t max_dimension) {
    if (recommended == 0 || !std::isfinite(retained)) {
        return recommended;
    }
    std::uint32_t result = recommended;
    if (retained < 1.0) {
        // Cut: down to a multiple of four texels (block-compressed and
        // half-resolution passes of a game's own, encoders), never under one
        // block.
        const double scaled = std::round(static_cast<double>(recommended) * std::max(retained, 0.0));
        result = static_cast<std::uint32_t>(scaled) / kCropSizeMultiple * kCropSizeMultiple;
        result = std::max(result, kCropSizeMultiple);
    }
    if (max_dimension != 0 && result > max_dimension) {
        result = max_dimension;
    }
    // A recommendation under one block stays as it is.
    return std::min(result, recommended);
}

namespace {

// One axis of CropQuadFocusFov, in tangents: {low, high}.
struct TangentWindow {
    double low{0.0}, high{0.0};
};

TangentWindow FocusWindow(double native_low, double native_high, double cropped_low, double cropped_high,
                          double center, double percent) {
    const double native_span = std::max(0.0001, native_high - native_low);
    const double size = native_span * std::clamp(percent, 1.0, 100.0) / 100.0;
    if (size >= cropped_high - cropped_low) {
        return {cropped_low, cropped_high};
    }
    double low = center - 0.5 * size;
    double high = center + 0.5 * size;
    if (low < cropped_low) {
        high += cropped_low - low;
        low = cropped_low;
    }
    if (high > cropped_high) {
        low -= high - cropped_high;
        high = cropped_high;
    }
    return {std::clamp(low, cropped_low, cropped_high), std::clamp(high, cropped_low, cropped_high)};
}

} // namespace

ViewFov CropQuadFocusFov(const ViewFov& native, const ViewFov& cropped, double horizontal_center,
                         double vertical_center, double horizontal_percent, double vertical_percent) {
    const double cropped_left = std::tan(cropped.angle_left), cropped_right = std::tan(cropped.angle_right);
    const double cropped_down = std::tan(cropped.angle_down), cropped_up = std::tan(cropped.angle_up);
    if (!std::isfinite(cropped_left) || !std::isfinite(cropped_right) || !std::isfinite(cropped_down) ||
        !std::isfinite(cropped_up) || cropped_right <= cropped_left || cropped_up <= cropped_down ||
        !std::isfinite(horizontal_center) || !std::isfinite(vertical_center)) {
        return cropped;
    }
    const TangentWindow horizontal =
        FocusWindow(std::tan(native.angle_left), std::tan(native.angle_right), cropped_left, cropped_right,
                    std::tan(horizontal_center), horizontal_percent);
    const TangentWindow vertical = FocusWindow(std::tan(native.angle_down), std::tan(native.angle_up), cropped_down,
                                               cropped_up, std::tan(vertical_center), vertical_percent);
    ViewFov focus = cropped;
    // An edge on the cropped eye's is that edge exactly, not its tangent's
    // angle again.
    focus.angle_left = horizontal.low == cropped_left ? cropped.angle_left : std::atan(horizontal.low);
    focus.angle_right = horizontal.high == cropped_right ? cropped.angle_right : std::atan(horizontal.high);
    focus.angle_down = vertical.low == cropped_down ? cropped.angle_down : std::atan(vertical.low);
    focus.angle_up = vertical.high == cropped_up ? cropped.angle_up : std::atan(vertical.high);
    return focus;
}

double CropQuadFocusShare(double percent, double retained) {
    const double own = (std::isfinite(percent) ? std::clamp(percent, 1.0, 100.0) : 100.0) / 100.0;
    if (!std::isfinite(retained)) {
        return own;
    }
    return std::min(own, std::clamp(retained, 0.0, 1.0));
}

CropGate DecideCropGate(const CropGateInput& input) {
    if (!input.configured) {
        return CropGate::kOff;
    }
    if (input.quadviews) {
        return CropGate::kQuadviews;
    }
    if (input.conflicting_layer) {
        return CropGate::kLayerConflict;
    }
    // Never assume a mutable FOV for a runtime that did not say so.
    if (!input.fov_mutable.value_or(false)) {
        return CropGate::kImmutable;
    }
    return CropGate::kApply;
}

std::string_view CropStateName(CropState state) {
    switch (state) {
    case CropState::kOff: return "off";
    case CropState::kRestart: return "restart";
    case CropState::kQuadviews: return "quadviews";
    case CropState::kLayerConflict: return "layer-conflict";
    case CropState::kImmutable: return "immutable";
    case CropState::kNotStereo: return "not-stereo";
    case CropState::kNoQuery: return "no-query";
    case CropState::kPending: return "pending";
    case CropState::kActive: return "active";
    case CropState::kFullSize: return "full-size";
    }
    return "off";
}

CropSwapchainFit JudgeCropSwapchain(std::uint32_t width, std::uint32_t height, const CropSwapchainExtents& extents) {
    if (width == 0 || height == 0 || extents.cropped_width == 0 || extents.cropped_height == 0 ||
        extents.native_width == 0 || extents.native_height == 0) {
        return CropSwapchainFit::kIgnored;
    }
    // A HUD, menu or overlay image, not an eye's.
    if (static_cast<double>(width) * height <
        0.25 * static_cast<double>(extents.cropped_width) * extents.cropped_height) {
        return CropSwapchainFit::kIgnored;
    }
    // Both eyes side by side: judge one eye's half.
    double eye_width = width;
    if (eye_width >= 1.5 * std::max(extents.native_width, extents.cropped_width)) {
        eye_width /= 2.0;
    }
    // An axis passes when it is nearer the cropped recommendation than the
    // native one; an axis without a crop always passes.
    const auto within = [](double observed, std::uint32_t cropped, std::uint32_t native) {
        if (cropped >= native) {
            return true;
        }
        return observed <= (static_cast<double>(cropped) + static_cast<double>(native)) / 2.0;
    };
    return within(eye_width, extents.cropped_width, extents.native_width) &&
                   within(height, extents.cropped_height, extents.native_height)
               ? CropSwapchainFit::kHonored
               : CropSwapchainFit::kFullSize;
}

CropSwapchainFit JudgeCropQuadPeripheral(std::uint32_t width, std::uint32_t height,
                                         const CropSwapchainExtents& extents) {
    if (width == 0 || height == 0 || extents.cropped_width == 0 || extents.cropped_height == 0 ||
        extents.native_width == 0 || extents.native_height == 0) {
        return CropSwapchainFit::kIgnored;
    }
    const auto within = [](double observed, std::uint32_t cropped, std::uint32_t native) {
        return cropped >= native || observed <= (static_cast<double>(cropped) + static_cast<double>(native)) / 2.0;
    };
    return within(width, extents.cropped_width, extents.native_width) &&
                   within(height, extents.cropped_height, extents.native_height)
               ? CropSwapchainFit::kHonored
               : CropSwapchainFit::kFullSize;
}

bool IsFovCropLayerName(std::string_view layer_name) {
    std::string lower(layer_name);
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return lower.find("xr_apilayer_mledour_fov_crop") != std::string::npos;
}

bool QuadViewsFoveatedWorksOn(int major_version, bool app_enabled_d3d11, bool app_enabled_d3d12_or_vulkan) {
    const bool direct3d11_only = major_version == 1;
    return app_enabled_d3d11 || (app_enabled_d3d12_or_vulkan && !direct3d11_only);
}

std::string QuadViewsFoveatedCropConflict(const QuadViewsFoveatedCropInput& input) {
    if (!input.works_on_application) {
        // It bypasses itself: nothing of this application's is changed.
        return "";
    }
    if (input.position == "above") {
        return "Quad-Views-Foveated is loaded above VectorXR and works on this game: it changes the views and their "
               "fields of view itself";
    }
    if (input.position == "below" && input.fov_override) {
        return "Quad-Views-Foveated is loaded below VectorXR and its settings change the field of view itself "
               "(fov_tangent_x / fov_tangent_y)";
    }
    return "";
}

bool QuadViewsFoveatedSettingsOverrideFov(std::string_view settings_text) {
    const auto trim = [](std::string_view text) {
        const auto space = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
        while (!text.empty() && space(text.front())) text.remove_prefix(1);
        while (!text.empty() && space(text.back())) text.remove_suffix(1);
        return text;
    };
    while (!settings_text.empty()) {
        const std::size_t end = settings_text.find('\n');
        const std::string_view line = trim(settings_text.substr(0, end));
        settings_text.remove_prefix(end == std::string_view::npos ? settings_text.size() : end + 1);
        if (line.empty() || line.front() == '#' || line.substr(0, 2) == "//") {
            continue;
        }
        const std::size_t equals = line.find('=');
        if (equals == std::string_view::npos) {
            continue;
        }
        std::string name(trim(line.substr(0, equals)));
        std::transform(name.begin(), name.end(), name.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (name != "fov_tangent_x" && name != "fov_tangent_y") {
            continue;
        }
        // A value that does not read as a number is taken for an override:
        // the crop is kept off sooner than applied on top of one.
        const std::string value(trim(line.substr(equals + 1)));
        char* parsed_end = nullptr;
        const float tangent = std::strtof(value.c_str(), &parsed_end);
        if (parsed_end == value.c_str() || !(tangent >= 1.0f)) {
            return true;
        }
    }
    return false;
}

std::string PerformanceCropToolkitAdvice(std::string_view toolkit_position) {
    if (toolkit_position == "above") {
        return "OpenXR Toolkit is loaded above VectorXR. Keep its FOV override off: two FOV changes compound.";
    }
    if (toolkit_position == "below") {
        return "OpenXR Toolkit is loaded below VectorXR, so it works from the runtime's uncropped views while the "
               "game renders the cropped ones. Its foveated rendering (fixed or eye-tracked) and its foveation mask "
               "are placed for the uncropped image and land off-centre and too wide on the cropped one; its "
               "upscaling or resolution override lowers the view size the crop then lowers again, so the two "
               "reductions compound; and its FOV override adds up with the crop's. Move OpenXR Toolkit above "
               "VectorXR in the layer order, or turn those Toolkit features off for this game.";
    }
    return "";
}

} // namespace depthxr
