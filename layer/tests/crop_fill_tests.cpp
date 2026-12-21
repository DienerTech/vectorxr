// Performance Crop's fill. With no argument, on the CPU alone: the picture
// (crop_fill.h: where the crop's edges fall in each eye's tangent space, the
// styles drawn against them, a PNG's loading, scaling and alpha) and the
// renderer (crop_fill_renderer.h) against a stand-in runtime and a stand-in
// upload path: the layer it submits, when it draws and uploads, and what
// keeps it off. With `d3d11`: the same renderer on the software adapter
// (WARP), the picture read back from the swapchain image it was copied to.
#include <windows.h>
#include <d3d11.h>
#include <d3d11_4.h>
#include <wrl/client.h>
#include <openxr/openxr_platform.h>

#include "depthxr/crop_fill.h"
#include "depthxr/crop_fill_renderer.h"
#include "depthxr/screenshot.h"
#include "test_d3d11_predicate.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace depthxr;
using Microsoft::WRL::ComPtr;

namespace {

int g_checks = 0;

void Expect(bool condition, const std::string& message) {
    ++g_checks;
    if (!condition) {
        throw std::runtime_error(message);
    }
}

bool Near(double lhs, double rhs, double tolerance = 1e-9) { return std::abs(lhs - rhs) <= tolerance; }

// A headset with asymmetric fields of view, mirrored between the eyes.
CropFillGeometry Geometry(double top, double bottom, double outer, double inner) {
    CropSettings crop;
    crop.top = top;
    crop.bottom = bottom;
    crop.outer = outer;
    crop.inner = inner;
    CropFillGeometry geometry;
    geometry.eyes[0].native = {-0.95, 0.80, 0.85, -0.90};
    geometry.eyes[1].native = {-0.80, 0.95, 0.85, -0.90};
    for (std::uint32_t i = 0; i < 2; ++i) {
        geometry.eyes[i].crop = CropFractionsForEye(crop, i);
    }
    return geometry;
}

// The same, each display turned outward by `degrees` about the vertical.
CropFillGeometry Canted(CropFillGeometry geometry, double degrees) {
    const double half = degrees * 3.14159265358979323846 / 360.0;
    geometry.eyes[0].orientation_y = std::sin(half); // a turn to the left
    geometry.eyes[0].orientation_w = std::cos(half);
    geometry.eyes[1].orientation_y = -std::sin(half);
    geometry.eyes[1].orientation_w = std::cos(half);
    return geometry;
}

CropFillSettings Settings(CropFillStyle style, double softness = 0.0) {
    CropFillSettings settings;
    settings.enabled = true;
    settings.style = style;
    settings.softness = softness;
    return settings;
}

double Luma(const CropFillColor& color) { return (color.red + color.green + color.blue) / 3.0; }

void TestNames() {
    for (const CropFillStyle style : {CropFillStyle::kHelmet, CropFillStyle::kVisor, CropFillStyle::kHalo,
                                      CropFillStyle::kColor, CropFillStyle::kImage}) {
        Expect(!CropFillStyleName(style).empty(), "Every style has a name");
    }
    Expect(CropFillStyleName(CropFillStyle::kHalo) == "halo" && CropFillStyleName(CropFillStyle::kImage) == "image" &&
               CropFillFitName(CropFillFit::kCover) == "cover" && CropFillFitName(CropFillFit::kContain) == "contain",
           "The names are the settings file's");
    CropFillSettings a = Settings(CropFillStyle::kHelmet), b = a;
    Expect(SameCropFillSettings(a, b), "Equal settings are the same");
    b.tint = 0x102030;
    Expect(!SameCropFillSettings(a, b), "A tint changes the settings");
    b = a;
    b.image_path = "C:\\x.png";
    Expect(!SameCropFillSettings(a, b), "A path changes the settings");
    b = a;
    b.softness = 31.0;
    Expect(!SameCropFillSettings(a, b), "A softness changes the settings");
    b = a;
    b.image_fit = CropFillFit::kCover;
    Expect(!SameCropFillSettings(a, b), "A fit changes the settings");
    b = a;
    b.rounding = 1.0;
    Expect(!SameCropFillSettings(a, b), "A corner rounding changes the settings");
}

void TestRectsFollowTheCropInTangentSpace() {
    const CropFillGeometry geometry = Geometry(10.0, 20.0, 15.0, 5.0);
    for (std::uint32_t eye = 0; eye < 2; ++eye) {
        const CropFillRect native = CropFillNativeRect(geometry.eyes[eye]);
        const CropFillRect kept = CropFillKeptRect(geometry.eyes[eye]);
        const double width = native.right - native.left, height = native.up - native.down;
        const double left = eye == 0 ? 0.15 : 0.05, right = eye == 0 ? 0.05 : 0.15;
        Expect(Near(native.left, std::tan(geometry.eyes[eye].native.angle_left)) &&
                   Near(native.up, std::tan(geometry.eyes[eye].native.angle_up)),
               "The native rectangle is the field of view's tangents");
        Expect(Near(kept.left, native.left + left * width) && Near(kept.right, native.right - right * width) &&
                   Near(kept.up, native.up - 0.10 * height) && Near(kept.down, native.down + 0.20 * height),
               "The kept rectangle is each edge moved in by its share of the span (outer is the left eye's left)");
        // The same rectangle the game's cropped projection has.
        const ViewFov cropped = CropViewFov(geometry.eyes[eye].native, geometry.eyes[eye].crop);
        Expect(Near(kept.left, std::tan(cropped.angle_left)) && Near(kept.down, std::tan(cropped.angle_down)),
               "The kept rectangle is the cropped field of view xrLocateViews gives the game");
        Expect(CropFillDistance(kept, 0.5 * (kept.left + kept.right), 0.5 * (kept.up + kept.down)) == 0.0 &&
                   CropFillDistance(kept, kept.left, kept.up) == 0.0,
               "Inside and on the rectangle the distance is 0");
        Expect(Near(CropFillDistance(kept, kept.left - 0.1, 0.0), 0.1) &&
                   Near(CropFillDistance(kept, 0.0, kept.up + 0.25), 0.25) &&
                   Near(CropFillDistance(kept, kept.right + 0.3, kept.down - 0.4), 0.5),
               "Outside it is the distance to the nearest edge or corner");
    }
    CropFillGeometry other = geometry;
    Expect(SameCropFillGeometry(geometry, other), "A geometry is the same as its copy");
    other.eyes[1].native.angle_right += 5e-5;
    Expect(SameCropFillGeometry(geometry, other), "A float's worth of field of view is the same picture");
    other.eyes[1].native.angle_right += 0.01;
    Expect(!SameCropFillGeometry(geometry, other), "A changed field of view is another picture");
    other = geometry;
    other.eyes[0].crop.top += 0.01;
    Expect(!SameCropFillGeometry(geometry, other), "A changed cut is another picture");
    other = Canted(geometry, 10.0);
    Expect(!SameCropFillGeometry(geometry, other), "A canted eye is another picture");
    CropFillGeometry negated = other;
    for (CropFillEye& eye : negated.eyes) {
        eye.orientation_y = -eye.orientation_y;
        eye.orientation_w = -eye.orientation_w;
    }
    Expect(SameCropFillGeometry(other, negated), "q and -q are one orientation");

    // Audit 2.26: non-zero convergence shifts the kept cutout horizontally
    // before cropping so it matches the game's convergence-shifted projection.
    CropFillGeometry converged = geometry;
    converged.eyes[0].convergence_shift = 0.08;
    converged.eyes[1].convergence_shift = -0.08;
    Expect(!SameCropFillGeometry(geometry, converged), "A changed convergence shift is another picture");
    for (std::uint32_t eye = 0; eye < 2; ++eye) {
        const CropFillRect kept = CropFillKeptRect(converged.eyes[eye]);
        const double shift = converged.eyes[eye].convergence_shift;
        ViewFov shifted_fov = converged.eyes[eye].native;
        shifted_fov.angle_left = std::atan(std::tan(shifted_fov.angle_left) + shift);
        shifted_fov.angle_right = std::atan(std::tan(shifted_fov.angle_right) + shift);
        const ViewFov cropped = CropViewFov(shifted_fov, converged.eyes[eye].crop);
        Expect(Near(kept.left, std::tan(cropped.angle_left)) && Near(kept.right, std::tan(cropped.angle_right)) &&
                   Near(kept.up, std::tan(cropped.angle_up)) && Near(kept.down, std::tan(cropped.angle_down)),
               "Kept cutout aligns with convergence-shifted cropped projection");
    }

    // Audit 2.26 pixel-level alignment: strong convergence (0.30, depthAnchor off)
    // with asymmetric outer crop pushes the inner edge of the kept projection past
    // the runtime's native FOV. CropFillOuterFov must expand the fill layer's FOV
    // to cover the shifted kept projection so the rasterized transparent cutout
    // aligns with the game's submitted FOV on all four edges (<= 1.5 px).
    CropFillGeometry strong{};
    const CropResolvedSettings strong_crop = {true, 15.0, 15.0, 15.0, 0.0};
    for (std::uint32_t eye = 0; eye < 2; ++eye) {
        strong.eyes[eye].native = {-0.85, 0.85, 0.85, -0.85};
        strong.eyes[eye].crop = CropFractionsForEye(strong_crop, eye);
        strong.eyes[eye].convergence_shift = eye == 0 ? 0.30 : -0.30;
    }
    CropFillSettings fill_settings = Settings(CropFillStyle::kColor);
    fill_settings.softness = 0.0;
    fill_settings.rounding = 0.0;
    constexpr int kEyeW = 512, kEyeH = 512;
    const CropFillBitmap bmp = RasterizeCropFill(fill_settings, strong, nullptr, kEyeW, kEyeH, true);
    for (std::uint32_t eye = 0; eye < 2; ++eye) {
        const ViewFov outer = CropFillOuterFov(strong.eyes[eye]);
        const CropFillRect kept = CropFillKeptRect(strong.eyes[eye]);
        const double fl = std::tan(outer.angle_left), fr = std::tan(outer.angle_right);
        const double fu = std::tan(outer.angle_up), fd = std::tan(outer.angle_down);
        Expect(fl <= kept.left + 1e-6 && fr >= kept.right - 1e-6,
               "CropFillOuterFov must contain the convergence-shifted kept FOV without clipping");
        const double exp_x_min = (kept.left - fl) / (fr - fl) * kEyeW;
        const double exp_x_max = (kept.right - fl) / (fr - fl) * kEyeW;
        const double exp_y_min = (fu - kept.up) / (fu - fd) * kEyeH;
        const double exp_y_max = (fu - kept.down) / (fu - fd) * kEyeH;
        int obs_x_min = kEyeW, obs_x_max = 0, obs_y_min = kEyeH, obs_y_max = 0;
        for (int y = 0; y < kEyeH; ++y) {
            for (int x = 0; x < kEyeW; ++x) {
                const std::uint32_t px = bmp.pixels[static_cast<std::size_t>(y) * kEyeW * 2 + eye * kEyeW + x];
                if ((px >> 24) < 128u) {
                    obs_x_min = std::min(obs_x_min, x);
                    obs_x_max = std::max(obs_x_max, x + 1);
                    obs_y_min = std::min(obs_y_min, y);
                    obs_y_max = std::max(obs_y_max, y + 1);
                }
            }
        }
        const double obs_cx = 0.5 * (obs_x_min + obs_x_max), exp_cx = 0.5 * (exp_x_min + exp_x_max);
        const double obs_cy = 0.5 * (obs_y_min + obs_y_max), exp_cy = 0.5 * (exp_y_min + exp_y_max);
        Expect(std::abs(obs_cx - exp_cx) <= 1.5 && std::abs(obs_cy - exp_cy) <= 1.5 &&
                   std::abs(obs_x_min - exp_x_min) <= 2.5 && std::abs(obs_x_max - exp_x_max) <= 2.5 &&
                   std::abs(obs_y_min - exp_y_min) <= 2.5 && std::abs(obs_y_max - exp_y_max) <= 2.5,
               "Convergence-shifted CropFill raster cutout misaligned with CropFillOuterFov");
    }
}

void TestStylesAreDrawnAgainstTheCropEdges() {
    // Two headsets and crops: what a style shows depends on the distance
    // from the kept rectangle alone, so it fits both.
    const CropFillGeometry geometries[] = {Geometry(10.0, 20.0, 15.0, 5.0), Canted(Geometry(0.0, 35.0, 8.0, 0.0), 10.0)};
    for (const CropFillGeometry& geometry : geometries) {
        const CropFillField field = CropFillCombinedField(geometry);
        for (const CropFillStyle style :
             {CropFillStyle::kHelmet, CropFillStyle::kVisor, CropFillStyle::kHalo, CropFillStyle::kColor}) {
            const CropFillSettings settings = Settings(style);
            for (std::uint32_t eye = 0; eye < 2; ++eye) {
                const CropFillRect kept = CropFillKeptRect(geometry.eyes[eye]);
                const CropFillRect native = CropFillNativeRect(geometry.eyes[eye]);
                const double cx = 0.5 * (kept.left + kept.right), cy = 0.5 * (kept.up + kept.down);
                // Under the game's image: black, to its very edge.
                for (const auto& [x, y] : {std::pair{cx, cy}, std::pair{kept.left, cy}, std::pair{kept.right, kept.up},
                                           std::pair{cx, kept.down}}) {
                    Expect(Luma(ShadeCropFill(settings, geometry, field, eye, x, y, nullptr)) == 0.0,
                           std::string(CropFillStyleName(style)) + ": the picture is black under the game's image");
                }
                // Past a cut edge: drawn.
                if (kept.down > native.down + 0.02) {
                    Expect(Luma(ShadeCropFill(settings, geometry, field, eye, cx, kept.down - 0.01, nullptr)) > 0.02,
                           std::string(CropFillStyleName(style)) + ": the picture shows below the kept rectangle");
                }
                if (kept.left > native.left + 0.02) {
                    Expect(Luma(ShadeCropFill(settings, geometry, field, eye, kept.left - 0.01, cy, nullptr)) > 0.02,
                           std::string(CropFillStyleName(style)) + ": the picture shows beside the kept rectangle");
                }
            }
        }
        // The helmet's lit lip hugs every cut edge, at the same distance.
        const CropFillSettings helmet = Settings(CropFillStyle::kHelmet);
        for (std::uint32_t eye = 0; eye < 2; ++eye) {
            const CropFillRect kept = CropFillKeptRect(geometry.eyes[eye]);
            const double cx = 0.5 * (kept.left + kept.right), cy = 0.5 * (kept.up + kept.down);
            const double lip_below = Luma(ShadeCropFill(helmet, geometry, field, eye, cx, kept.down - 0.004, nullptr));
            const double lip_left = Luma(ShadeCropFill(helmet, geometry, field, eye, kept.left - 0.004, cy, nullptr));
            const double lip_corner = Luma(ShadeCropFill(helmet, geometry, field, eye, kept.right + 0.004 * 0.6,
                                                         kept.down - 0.004 * 0.8, nullptr));
            const double shell = Luma(ShadeCropFill(helmet, geometry, field, eye, cx, kept.down - 0.2, nullptr));
            Expect(Near(lip_below, lip_left, 1e-9) && Near(lip_below, lip_corner, 1e-9),
                   "The helmet's lip is the same along every edge and around the corners");
            Expect(lip_below > 0.8 && shell < 0.45 && shell > 0.1,
                   "The helmet is a bright lip at the opening and a darker shell away from it");
        }
    }
    // The visor's bright line runs at its own distance from the opening.
    const CropFillGeometry geometry = Geometry(12.0, 12.0, 12.0, 0.0);
    const CropFillField field = CropFillCombinedField(geometry);
    const CropFillRect kept = CropFillKeptRect(geometry.eyes[0]);
    const double cy = 0.5 * (kept.up + kept.down);
    const CropFillSettings visor = Settings(CropFillStyle::kVisor);
    Expect(Luma(ShadeCropFill(visor, geometry, field, 0, kept.left - 0.042, cy, nullptr)) > 0.85 &&
               Luma(ShadeCropFill(visor, geometry, field, 0, kept.left - 0.015, cy, nullptr)) < 0.3 &&
               Luma(ShadeCropFill(visor, geometry, field, 0, kept.left - 0.08, cy, nullptr)) < 0.3,
           "The visor's accent line lies between its dark frame's bands");
    // The halo's bar is over the opening, lowest straight ahead.
    const CropFillSettings halo = Settings(CropFillStyle::kHalo);
    const double bar = Luma(ShadeCropFill(halo, geometry, field, 0, 0.0, kept.up + 0.07, nullptr));
    const double cockpit = Luma(ShadeCropFill(halo, geometry, field, 0, 0.0, kept.down - 0.07, nullptr));
    Expect(bar > 0.6 && cockpit < 0.15, "The halo's bar is lit above the opening, the cockpit dark below");
    const double beside = Luma(ShadeCropFill(halo, geometry, field, 0, 0.6, kept.up + 0.02, nullptr));
    const double ahead = Luma(ShadeCropFill(halo, geometry, field, 0, 0.0, kept.up + 0.02, nullptr));
    Expect(ahead > beside + 0.05, "The halo's bar rises to the sides");
    // Not an edge shape: the same in both eyes for the same direction.
    Expect(Near(Luma(ShadeCropFill(halo, geometry, field, 0, 0.1, kept.up + 0.06, nullptr)),
                Luma(ShadeCropFill(halo, geometry, field, 1, 0.1, kept.up + 0.06, nullptr))),
           "Both eyes see the halo's bar in the same direction");
}

void TestControls() {
    const CropFillGeometry geometry = Geometry(10.0, 10.0, 10.0, 0.0);
    const CropFillField field = CropFillCombinedField(geometry);
    const CropFillRect kept = CropFillKeptRect(geometry.eyes[0]);
    const double cx = 0.5 * (kept.left + kept.right);
    const auto below = [&](const CropFillSettings& settings, double distance) {
        return ShadeCropFill(settings, geometry, field, 0, cx, kept.down - distance, nullptr);
    };
    CropFillSettings color = Settings(CropFillStyle::kColor);
    Expect(Near(Luma(below(color, 0.05)), 1.0), "The plain fill at full opacity and brightness is the tint (white)");
    color.tint = 0xFF8000;
    const CropFillColor tinted = below(color, 0.05);
    Expect(Near(tinted.red, 1.0) && Near(tinted.green, 128.0 / 255.0) && tinted.blue == 0.0,
           "The tint multiplies each channel");
    color.opacity = 50.0;
    Expect(Near(below(color, 0.05).red, 0.5), "Opacity mixes the picture toward the cut area's black");
    color.brightness = 50.0;
    Expect(Near(below(color, 0.05).red, 0.25), "Brightness scales the picture too");
    color.opacity = 100.0;
    color.brightness = 200.0;
    Expect(Near(below(color, 0.05).green, 1.0), "Brightness over 100 brightens, to white at most");
    color.opacity = 0.0;
    Expect(Luma(below(color, 0.05)) == 0.0, "Opacity 0 leaves the cut area black");

    // Softness: the picture fades in from the game's edge.
    CropFillSettings soft = Settings(CropFillStyle::kColor, 50.0);
    const double fade = CropFillFadeDistance(soft);
    Expect(fade > 0.1 && fade < 0.25 && CropFillFadeDistance(Settings(CropFillStyle::kColor, 0.0)) == 0.0 &&
               Near(CropFillFadeDistance(Settings(CropFillStyle::kColor, 100.0)), 2.0 * fade),
           "The fade's length follows the softness");
    Expect(Luma(below(soft, 1e-6)) < 1e-6, "A soft fill starts from black at the game's edge");
    Expect(Near(Luma(below(soft, 0.5 * fade)), 0.5, 1e-9), "Half way through the fade it is half shown");
    Expect(Near(Luma(below(soft, fade)), 1.0) && Near(Luma(below(soft, 2.0 * fade)), 1.0),
           "Past the fade it is fully shown");
    double previous = 0.0;
    for (int i = 1; i <= 20; ++i) {
        const double value = Luma(below(soft, fade * i / 20.0));
        Expect(value >= previous, "The fade only rises away from the edge");
        previous = value;
    }
    Expect(Near(Luma(below(Settings(CropFillStyle::kColor, 0.0), 1e-6)), 1.0),
           "Softness 0 is a hard edge (under the game's image's own)");
    // A shape starts where the fade ends: a soft edge fades the helmet's lip
    // in from black, it does not hide it.
    const CropFillSettings soft_helmet = Settings(CropFillStyle::kHelmet, 50.0);
    Expect(Near(Luma(below(soft_helmet, fade + 0.004)), 0.85, 1e-9) &&
               Near(Luma(below(soft_helmet, 0.5 * fade)), 0.5 * 0.85, 1e-9) && Luma(below(soft_helmet, fade + 0.2)) < 0.45,
           "With a soft edge the helmet's lip sits at the end of the fade, the shell behind it");
}

// Corner rounding: the opening is one shape by direction from the head, the
// kept rectangles' box at 0 and the ellipse inside it at 100, and the fill
// (its fade and shapes included) follows the rounded edge.
void TestCornerRounding() {
    constexpr double kPi = 3.14159265358979323846;
    // The shape itself, in directions.
    const CropFillField box{-0.8, 0.6, -0.5, 0.3};
    const double cx = -0.1, cy = -0.1, hw = 0.7, hh = 0.4;
    const auto at = [&](double rounding, double azimuth, double elevation) {
        return CropFillOpeningDistance(box, rounding, {azimuth, elevation});
    };
    Expect(Near(at(0.0, cx + hw + 0.1, cy), 0.1) && Near(at(0.0, cx, cy - hh - 0.2), 0.2) &&
               Near(at(0.0, cx + hw + 0.3, cy + hh + 0.4), 0.5) && at(0.0, cx + hw - 0.01, cy + hh - 0.01) < 0.0 &&
               Near(at(0.0, cx, cy), -hh),
           "Without rounding the shape is the box");
    for (const double rounding : {0.25, 0.5, 1.0}) {
        Expect(Near(at(rounding, cx + hw + 0.1, cy), 0.1) && Near(at(rounding, cx, cy + hh + 0.2), 0.2) &&
                   Near(at(rounding, cx - hw, cy), 0.0) && Near(at(rounding, cx, cy - hh), 0.0),
               "A rounded shape still touches the box at the middle of each side");
        Expect(at(rounding, cx + hw - 1e-3, cy + hh - 1e-3) > 0.0 && at(rounding, cx - hw + 1e-3, cy - hh + 1e-3) > 0.0,
               "A rounded shape leaves the box's corners outside");
        Expect(at(rounding, cx, cy) < 0.0, "Its middle is inside");
    }
    Expect(at(0.25, cx + hw - 1e-3, cy + hh - 1e-3) < at(0.5, cx + hw - 1e-3, cy + hh - 1e-3) &&
               at(0.5, cx + hw - 1e-3, cy + hh - 1e-3) < at(1.0, cx + hw - 1e-3, cy + hh - 1e-3),
           "More rounding cuts more of a corner");
    // At 1 it is the ellipse: points on it are at no distance, and a point's
    // distance is the length to the nearest of many points on it.
    double worst_on = 0.0, worst_off = 0.0;
    for (int i = 0; i < 64; ++i) {
        const double angle = 2.0 * kPi * (i + 0.37) / 64.0;
        worst_on = std::max(worst_on, std::abs(at(1.0, cx + hw * std::cos(angle), cy + hh * std::sin(angle))));
        const double px = cx + 1.3 * hw * std::cos(angle), py = cy + 1.6 * hh * std::sin(angle);
        double nearest = 1e9;
        for (int k = 0; k < 20000; ++k) {
            const double on = 2.0 * kPi * k / 20000.0;
            nearest = std::min(nearest, std::hypot(px - (cx + hw * std::cos(on)), py - (cy + hh * std::sin(on))));
        }
        worst_off = std::max(worst_off, std::abs(at(1.0, px, py) - nearest));
    }
    Expect(worst_on < 1e-6 && worst_off < 1e-4, "At full rounding the shape is the ellipse inside the box");
    // A corner's curve meets the straight sides without a step.
    Expect(Near(at(0.5, cx + 0.5 * hw + 1e-9, cy + hh + 0.05), at(0.5, cx + 0.5 * hw - 1e-9, cy + hh + 0.05), 1e-6),
           "The corner's distance joins the side's");

    for (const double cant : {0.0, 20.0}) {
        const CropFillGeometry geometry = Canted(Geometry(10.0, 20.0, 15.0, 0.0), cant);
        const CropFillField field = CropFillCombinedField(geometry);
        const CropFillField opening = CropFillKeptField(geometry);
        {
            // Against the whole images' corners, measured the same way.
            const CropFillRect left = CropFillNativeRect(geometry.eyes[0]), right = CropFillNativeRect(geometry.eyes[1]);
            const CropFillDirection low = CropFillOpeningDirection(geometry.eyes[0], left.left, left.down);
            const CropFillDirection high = CropFillOpeningDirection(geometry.eyes[1], right.right, right.up);
            Expect(opening.azimuth_min > low.azimuth && opening.azimuth_max < high.azimuth &&
                       opening.elevation_min > low.elevation && opening.elevation_max < high.elevation &&
                       opening.azimuth_min < -0.3 && opening.azimuth_max > 0.3 && opening.elevation_min < -0.3 &&
                       opening.elevation_max > 0.3,
                   "The opening's box is the kept rectangles', inside the whole field of view");
        }
        // An uncanted eye's kept corner is the box's: the least rounding
        // rounds it, and none leaves it.
        if (cant == 0.0) {
            const CropFillRect kept = CropFillKeptRect(geometry.eyes[0]);
            const CropFillDirection corner = CropFillOpeningDirection(geometry.eyes[0], kept.left, kept.up);
            Expect(Near(corner.azimuth, opening.azimuth_min) && Near(corner.elevation, opening.elevation_max),
                   "The left eye's outer upper corner is the box's");
            CropFillSettings slight = Settings(CropFillStyle::kColor);
            slight.rounding = 5.0;
            Expect(Luma(ShadeCropFill(slight, geometry, field, 0, kept.left + 1e-3, kept.up - 1e-3, nullptr)) > 0.0 &&
                       Luma(ShadeCropFill(slight, geometry, field, 0, kept.left + 0.1, kept.up - 0.1, nullptr)) == 0.0,
                   "A little rounding already rounds the corner, and only the corner");
        }
        CropFillSettings square = Settings(CropFillStyle::kColor);
        CropFillSettings round = square;
        round.rounding = 100.0;
        CropFillSettings half = square;
        half.rounding = 50.0;
        bool same_at_zero = true, only_adds = true, follows_shape = true, eyes_agree = true;
        int corners_filled = 0, opening_clear = 0, both = 0;
        for (std::uint32_t eye = 0; eye < 2; ++eye) {
            const CropFillRect native = CropFillNativeRect(geometry.eyes[eye]);
            const CropFillRect kept = CropFillKeptRect(geometry.eyes[eye]);
            for (int row = 0; row < 80; ++row) {
                for (int column = 0; column < 80; ++column) {
                    const double x = native.left + (column + 0.5) / 80.0 * (native.right - native.left);
                    const double y = native.down + (row + 0.5) / 80.0 * (native.up - native.down);
                    const double plain = Luma(ShadeCropFill(square, geometry, field, eye, x, y, nullptr));
                    CropFillSettings zero = square;
                    zero.rounding = 0.0;
                    same_at_zero = same_at_zero && plain == Luma(ShadeCropFill(zero, geometry, field, eye, x, y, nullptr));
                    const double rounded = Luma(ShadeCropFill(round, geometry, field, eye, x, y, nullptr));
                    const double halfway = Luma(ShadeCropFill(half, geometry, field, eye, x, y, nullptr));
                    only_adds = only_adds && rounded >= plain && halfway >= plain && rounded >= halfway;
                    // What the fill covers is what lies outside the kept
                    // rectangle or outside the head's shape.
                    const double shape =
                        CropFillOpeningDistance(opening, 1.0, CropFillOpeningDirection(geometry.eyes[eye], x, y));
                    const bool in_rect = CropFillDistance(kept, x, y) <= 0.0;
                    follows_shape = follows_shape && (rounded > 0.0) == (!in_rect || shape > 0.0);
                    corners_filled += in_rect && rounded > 0.0;
                    opening_clear += in_rect && rounded == 0.0;
                    if (cant == 0.0 && in_rect) {
                        // Uncanted eyes look the same way: a point of one is
                        // the same direction in the other.
                        const std::uint32_t other = 1 - eye;
                        if (CropFillDistance(CropFillKeptRect(geometry.eyes[other]), x, y) <= 0.0) {
                            ++both;
                            eyes_agree = eyes_agree &&
                                         (rounded > 0.0) ==
                                             (Luma(ShadeCropFill(round, geometry, field, other, x, y, nullptr)) > 0.0);
                        }
                    }
                }
            }
        }
        Expect(same_at_zero, "Rounding 0 is the picture without the setting, value for value");
        Expect(only_adds, "Rounding only adds fill, more of it with more rounding");
        Expect(follows_shape && corners_filled > 200 && opening_clear > 2000,
               "A rounded fill covers the corners of the game's image and leaves the shape's inside open");
        Expect(cant != 0.0 || (eyes_agree && both > 1000), "Both eyes see one opening where both see the game's image");

        // The nose-side edge stays the crop's: the other eye sees farther
        // that way here, so the head's shape is wider there.
        const CropFillRect kept = CropFillKeptRect(geometry.eyes[0]);
        const double middle = 0.5 * (kept.down + kept.up);
        Expect(Luma(ShadeCropFill(round, geometry, field, 0, kept.right - 1e-3, middle, nullptr)) == 0.0 &&
                   Luma(ShadeCropFill(round, geometry, field, 0, kept.right + 1e-3, middle, nullptr)) > 0.0,
               "The left eye's nose-side edge is still the kept rectangle's");

        // The fade follows the rounded edge: from the opening's middle toward
        // a kept corner it starts from black at the curve, only rises, and
        // grows as fast as distance does (softness 100: 0.35 tangent units).
        CropFillSettings soft = round;
        soft.softness = 100.0;
        const double fade = CropFillFadeDistance(soft);
        const double from_x = 0.5 * (kept.left + kept.right), to_x = kept.left, to_y = kept.down;
        const auto along = [&](double t, double& x, double& y) {
            x = from_x + t * (to_x - from_x);
            y = middle + t * (to_y - middle);
        };
        const auto luma_at = [&](double x, double y) { return Luma(ShadeCropFill(soft, geometry, field, 0, x, y, nullptr)); };
        double low = 0.0, high = 1.0;
        for (int i = 0; i < 50; ++i) {
            const double t = 0.5 * (low + high);
            double x = 0.0, y = 0.0;
            along(t, x, y);
            (luma_at(x, y) > 0.0 ? high : low) = t;
        }
        Expect(low > 0.3 && high < 0.99, "The curve crosses the diagonal inside the kept rectangle");
        double previous = 0.0;
        bool rises = true;
        for (int i = 0; i <= 40; ++i) {
            double x = 0.0, y = 0.0;
            along(high + (1.0 - high) * i / 40.0, x, y);
            const double value = luma_at(x, y);
            rises = rises && value >= previous - 1e-12;
            previous = value;
        }
        double edge_x = 0.0, edge_y = 0.0;
        along(high + 1e-6, edge_x, edge_y);
        Expect(rises && luma_at(edge_x, edge_y) < 1e-6, "A soft rounded fill starts from black at the curve and only rises");
        // The distance behind the fade, read back from it (the fade is
        // t*t*(3-2t) of distance/fade): one step along its steepest
        // direction is one step of distance.
        const auto distance_at = [&](double x, double y) {
            const double value = luma_at(x, y);
            double a = 0.0, b = 1.0;
            for (int i = 0; i < 50; ++i) {
                const double t = 0.5 * (a + b);
                (t * t * (3.0 - 2.0 * t) > value ? b : a) = t;
            }
            return 0.5 * (a + b) * fade;
        };
        double x = 0.0, y = 0.0;
        along(high + 0.25 * (1.0 - high), x, y);
        const double here = distance_at(x, y);
        constexpr double step = 1e-3;
        const double slope = std::hypot((distance_at(x + step, y) - here) / step, (distance_at(x, y + step) - here) / step);
        Expect(here > 0.005 && here < fade && slope > 0.9 && slope < 1.1,
               "The rounded edge's distance is in the eye's tangent units");
    }

    // The raster: nothing of the fill on the opening or within a texel of it,
    // the game's corners covered, a blended edge along the curve.
    const CropFillGeometry geometry = Geometry(10.0, 20.0, 15.0, 0.0);
    CropFillSettings settings = Settings(CropFillStyle::kHelmet, 20.0);
    constexpr int width = 96, height = 64;
    const CropFillBitmap plain = RasterizeCropFill(settings, geometry, nullptr, width, height, true);
    settings.rounding = 0.0;
    Expect(RasterizeCropFill(settings, geometry, nullptr, width, height, true).pixels == plain.pixels,
           "At rounding 0 the bitmap is the one without the setting");
    settings.rounding = 80.0;
    const CropFillBitmap round = RasterizeCropFill(settings, geometry, nullptr, width, height, true);
    Expect(round.pixels != plain.pixels, "Rounding changes the bitmap");
    const CropFillField field = CropFillCombinedField(geometry);
    bool opening_clear = true, keeps_outside = true;
    int corner_opaque = 0, corner_partial = 0;
    for (std::uint32_t eye = 0; eye < 2; ++eye) {
        const CropFillRect native = CropFillNativeRect(geometry.eyes[eye]);
        const CropFillRect kept = CropFillKeptRect(geometry.eyes[eye]);
        for (int row = 0; row < height; ++row) {
            for (int column = 0; column < width; ++column) {
                const std::size_t index = static_cast<std::size_t>(row) * width * 2 + eye * width + column;
                const double x = native.left + (column + 0.5) / width * (native.right - native.left);
                const double y = native.up - (row + 0.5) / height * (native.up - native.down);
                const bool in_rect = CropFillDistance(kept, x, y) <= 0.0;
                CropFillSettings probe = Settings(CropFillStyle::kColor);
                probe.rounding = settings.rounding;
                const bool open = Luma(ShadeCropFill(probe, geometry, field, eye, x, y, nullptr)) == 0.0;
                opening_clear = opening_clear && (!open || round.pixels[index] == 0);
                // Outside the rectangle, as far from the curve as from the
                // rectangle or farther, the texel is as covered as before.
                keeps_outside = keeps_outside && (in_rect || (round.pixels[index] >> 24) >= (plain.pixels[index] >> 24));
                if (in_rect && !open) {
                    corner_opaque += (round.pixels[index] >> 24) == 0xFF;
                    corner_partial += (round.pixels[index] >> 24) > 0 && (round.pixels[index] >> 24) < 0xFF;
                }
            }
        }
    }
    Expect(opening_clear && keeps_outside, "The rounded bitmap is clear on the opening and no less covered around it");
    Expect(corner_opaque > 100 && corner_partial > 4, "It covers the game's corners, with a blended edge along the curve");
}

void TestHeadDirectionsAndTheCombinedField() {
    const CropFillGeometry straight = Geometry(0.0, 0.0, 10.0, 0.0);
    const CropFillDirection ahead = CropFillHeadDirection(straight.eyes[0], 0.0, 0.0);
    Expect(Near(ahead.azimuth, 0.0) && Near(ahead.elevation, 0.0), "An uncanted eye's centre is straight ahead");
    const CropFillDirection right = CropFillHeadDirection(straight.eyes[0], std::tan(0.5), 0.0);
    Expect(Near(right.azimuth, 0.5) && Near(right.elevation, 0.0), "Its tangent to the right is that angle of azimuth");
    const CropFillDirection up = CropFillHeadDirection(straight.eyes[0], 0.0, std::tan(0.4));
    Expect(Near(up.azimuth, 0.0) && Near(up.elevation, 0.4), "Its tangent upward is that angle of elevation");

    const CropFillGeometry canted = Canted(straight, 10.0);
    const double ten = 10.0 * 3.14159265358979323846 / 180.0;
    Expect(Near(CropFillHeadDirection(canted.eyes[0], 0.0, 0.0).azimuth, -ten) &&
               Near(CropFillHeadDirection(canted.eyes[1], 0.0, 0.0).azimuth, ten),
           "A canted display's centre looks outward by its cant");
    Expect(Near(CropFillHeadDirection(canted.eyes[0], std::tan(ten), 0.0).azimuth, 0.0, 1e-12),
           "Straight ahead is the cant's tangent inward in a canted eye's image");

    const CropFillField field = CropFillCombinedField(straight);
    Expect(Near(field.azimuth_min, -0.95) && Near(field.azimuth_max, 0.95),
           "The combined field spans the left eye's left to the right eye's right");
    // At the image's top corners the elevation is lower than at its top's middle.
    Expect(Near(field.elevation_max, 0.85) && Near(field.elevation_min, -0.90),
           "Its elevation spans the eyes' up and down angles");
    const CropFillField wide = CropFillCombinedField(canted);
    Expect(Near(wide.azimuth_min, -0.95 - ten) && Near(wide.azimuth_max, 0.95 + ten),
           "Canted displays widen the combined field by their cant");
}

void TestImageCoordinates() {
    const CropFillField field{-1.0, 1.0, -0.5, 0.5};
    double u = -1.0, v = -1.0;
    Expect(CropFillImageCoordinates(field, CropFillFit::kStretch, 400, 300, {-1.0, 0.5}, u, v) && Near(u, 0.0) &&
               Near(v, 0.0),
           "Stretched, the picture's top left is the field's upper left");
    Expect(CropFillImageCoordinates(field, CropFillFit::kStretch, 400, 300, {1.0, -0.5}, u, v) && Near(u, 1.0) &&
               Near(v, 1.0),
           "Stretched, its bottom right is the field's lower right");
    Expect(CropFillImageCoordinates(field, CropFillFit::kStretch, 400, 300, {0.5, 0.0}, u, v) && Near(u, 0.75) &&
               Near(v, 0.5),
           "Stretched, directions map linearly by angle");
    // A square picture in a field twice as wide as high.
    Expect(CropFillImageCoordinates(field, CropFillFit::kCover, 100, 100, {1.0, 0.0}, u, v) && Near(u, 1.0) &&
               Near(v, 0.5),
           "Covering, the picture's sides reach the field's");
    Expect(CropFillImageCoordinates(field, CropFillFit::kCover, 100, 100, {0.0, 0.5}, u, v) && Near(u, 0.5) &&
               Near(v, 0.25),
           "Covering, its top and bottom quarters are cut off");
    Expect(CropFillImageCoordinates(field, CropFillFit::kContain, 100, 100, {0.5, 0.5}, u, v) && Near(u, 1.0) &&
               Near(v, 0.0),
           "Contained, the picture's height fills the field's");
    Expect(!CropFillImageCoordinates(field, CropFillFit::kContain, 100, 100, {0.75, 0.0}, u, v),
           "Contained, the field beside the picture is outside it");
    Expect(!CropFillImageCoordinates(field, CropFillFit::kStretch, 0, 100, {0.0, 0.0}, u, v) &&
               !CropFillImageCoordinates({0.0, 0.0, 0.0, 0.0}, CropFillFit::kStretch, 10, 10, {0.0, 0.0}, u, v),
           "No picture or no field maps nowhere");
}

std::uint32_t Crc32(const std::uint8_t* data, std::size_t size, std::uint32_t crc = 0) {
    crc = ~crc;
    for (std::size_t i = 0; i < size; ++i) {
        crc ^= data[i];
        for (int bit = 0; bit < 8; ++bit) {
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
        }
    }
    return ~crc;
}

// A PNG with an alpha channel (8-bit RGBA, stored uncompressed), as a paint
// program saves one.
void WriteAlphaPng(const std::filesystem::path& path, const CropFillImage& image) {
    std::vector<std::uint8_t> raw;
    for (int y = 0; y < image.height; ++y) {
        raw.push_back(0); // no filter
        raw.insert(raw.end(), image.rgba.begin() + static_cast<std::ptrdiff_t>(y) * image.width * 4,
                   image.rgba.begin() + static_cast<std::ptrdiff_t>(y + 1) * image.width * 4);
    }
    std::vector<std::uint8_t> zlib = {0x78, 0x01};
    std::uint32_t a = 1, b = 0;
    for (const std::uint8_t byte : raw) {
        a = (a + byte) % 65521;
        b = (b + a) % 65521;
    }
    for (std::size_t offset = 0; offset < raw.size();) {
        const std::size_t count = std::min<std::size_t>(65535, raw.size() - offset);
        zlib.push_back(offset + count == raw.size() ? 1 : 0);
        zlib.push_back(static_cast<std::uint8_t>(count & 0xFF));
        zlib.push_back(static_cast<std::uint8_t>(count >> 8));
        zlib.push_back(static_cast<std::uint8_t>(~count & 0xFF));
        zlib.push_back(static_cast<std::uint8_t>((~count >> 8) & 0xFF));
        zlib.insert(zlib.end(), raw.begin() + static_cast<std::ptrdiff_t>(offset),
                    raw.begin() + static_cast<std::ptrdiff_t>(offset + count));
        offset += count;
    }
    const std::uint32_t adler = (b << 16) | a;
    for (int shift = 24; shift >= 0; shift -= 8) {
        zlib.push_back(static_cast<std::uint8_t>(adler >> shift));
    }
    std::ofstream file(path, std::ios::binary);
    const auto big = [&](std::uint32_t value) {
        const char bytes[4] = {static_cast<char>(value >> 24), static_cast<char>(value >> 16),
                               static_cast<char>(value >> 8), static_cast<char>(value)};
        file.write(bytes, 4);
    };
    const auto chunk = [&](const char* type, const std::vector<std::uint8_t>& data) {
        big(static_cast<std::uint32_t>(data.size()));
        file.write(type, 4);
        file.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
        std::uint32_t crc = Crc32(reinterpret_cast<const std::uint8_t*>(type), 4);
        crc = Crc32(data.data(), data.size(), crc);
        big(crc);
    };
    file.write("\x89PNG\r\n\x1a\n", 8);
    std::vector<std::uint8_t> header(13);
    header[3] = static_cast<std::uint8_t>(image.width);
    header[2] = static_cast<std::uint8_t>(image.width >> 8);
    header[7] = static_cast<std::uint8_t>(image.height);
    header[6] = static_cast<std::uint8_t>(image.height >> 8);
    header[8] = 8; // bits per channel
    header[9] = 6; // RGBA
    chunk("IHDR", header);
    chunk("IDAT", zlib);
    chunk("IEND", {});
}

std::filesystem::path ScratchFolder() {
    std::error_code error;
    const std::filesystem::path folder = std::filesystem::temp_directory_path() /
                                         (L"vectorxr-crop-fill-tests-" + std::to_wstring(GetCurrentProcessId()));
    std::filesystem::create_directories(folder, error);
    return folder;
}

bool LoadPng(const std::string& path, CropFillImage& image, std::string& error) {
    const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    std::uint32_t width = 0, height = 0;
    const bool read =
        ReadPng(std::filesystem::path(std::u8string(path.begin(), path.end())), image.rgba, width, height, error);
    if (SUCCEEDED(com)) {
        CoUninitialize();
    }
    image.width = static_cast<int>(width);
    image.height = static_cast<int>(height);
    return read;
}

std::string Utf8(const std::filesystem::path& path) {
    const std::u8string text = path.u8string();
    return std::string(text.begin(), text.end());
}

void TestPngLoadScaleAndAlpha() {
    // Left half opaque red, right half green at half alpha, one fully
    // transparent blue texel in the top right corner.
    CropFillImage source;
    source.width = 8;
    source.height = 4;
    source.rgba.resize(8 * 4 * 4);
    for (int y = 0; y < 4; ++y) {
        for (int x = 0; x < 8; ++x) {
            std::uint8_t* texel = &source.rgba[(y * 8 + x) * 4];
            if (x < 4) {
                texel[0] = 255;
                texel[3] = 255;
            } else {
                texel[1] = 200;
                texel[3] = 128;
            }
        }
    }
    std::uint8_t* corner = &source.rgba[7 * 4];
    corner[0] = 0;
    corner[1] = 0;
    corner[2] = 255;
    corner[3] = 0;
    const std::filesystem::path folder = ScratchFolder();
    const std::filesystem::path path = folder / L"vis\u00F6r.png"; // a non-ASCII name
    WriteAlphaPng(path, source);
    CropFillImage loaded;
    std::string error;
    Expect(LoadPng(Utf8(path), loaded, error), "A PNG with an alpha channel loads from a UTF-8 path: " + error);
    Expect(loaded.Valid() && loaded.width == 8 && loaded.height == 4 && loaded.rgba == source.rgba,
           "Its colours and alpha come back as saved, not premultiplied");
    CropFillImage missing;
    Expect(!LoadPng(Utf8(folder / L"none.png"), missing, error) && !error.empty(), "A missing PNG is an error");

    // Scaling: halved until it fits, colours weighed by alpha.
    const CropFillImage half = ShrinkCropFillImage(source, 4);
    Expect(half.Valid() && half.width == 4 && half.height == 2, "A picture is halved until its longer side fits");
    Expect(half.rgba[0] == 255 && half.rgba[3] == 255, "Opaque texels average to themselves");
    const std::uint8_t* mixed = &half.rgba[(0 * 4 + 3) * 4]; // three half-green texels and the transparent one
    Expect(mixed[0] == 0 && mixed[1] == 200 && mixed[2] == 0 && mixed[3] == 96,
           "A transparent texel adds no colour to its neighbours, only less alpha");
    Expect(ShrinkCropFillImage(source, 8).width == 8, "A picture that fits is left alone");
    const CropFillImage tiny = ShrinkCropFillImage(source, 1);
    Expect(tiny.Valid() && tiny.width == 1 && tiny.height == 1, "It halves down to one texel at most");

    // In the picture: stretched over both eyes' field, alpha over black.
    const CropFillGeometry geometry = Geometry(20.0, 20.0, 20.0, 0.0);
    const CropFillField field = CropFillCombinedField(geometry);
    CropFillSettings settings = Settings(CropFillStyle::kImage);
    const CropFillRect kept = CropFillKeptRect(geometry.eyes[0]);
    const CropFillRect native = CropFillNativeRect(geometry.eyes[0]);
    const CropFillColor red = ShadeCropFill(settings, geometry, field, 0, native.left + 0.02, 0.0, &loaded);
    Expect(Near(red.red, 1.0, 1e-6) && red.green == 0.0 && red.blue == 0.0,
           "The picture's left half shows at the left of the left eye");
    const CropFillRect right_native = CropFillNativeRect(geometry.eyes[1]);
    const CropFillColor green = ShadeCropFill(settings, geometry, field, 1, right_native.right - 0.02, -0.5, &loaded);
    Expect(green.red == 0.0 && Near(green.green, 200.0 / 255.0 * 128.0 / 255.0, 1e-6) && green.blue == 0.0,
           "A half-transparent texel shows at half strength over black");
    Expect(Luma(ShadeCropFill(settings, geometry, field, 0, 0.5 * (kept.left + kept.right), 0.0, &loaded)) == 0.0,
           "The picture is black under the game's image too");
    Expect(Luma(ShadeCropFill(settings, geometry, field, 0, native.left + 0.02, 0.0, nullptr)) == 0.0,
           "Without a picture the image style is black");
    // The same direction in both eyes shows the same texel: one picture, not two.
    const double x = 0.1, y = kept.up + 0.05;
    const CropFillColor left_eye = ShadeCropFill(settings, geometry, field, 0, x, y, &loaded);
    const CropFillColor right_eye = ShadeCropFill(settings, geometry, field, 1, x, y, &loaded);
    Expect(Near(left_eye.red, right_eye.red) && Near(left_eye.green, right_eye.green) && Luma(left_eye) > 0.0,
           "Both eyes see the picture in the same direction");
    settings.tint = 0x808080;
    Expect(Near(ShadeCropFill(settings, geometry, field, 0, native.left + 0.02, 0.0, &loaded).red, 128.0 / 255.0, 1e-6),
           "The tint multiplies a picture's colours");
    // Contained: nothing beside the picture.
    settings = Settings(CropFillStyle::kImage);
    settings.image_fit = CropFillFit::kContain;
    CropFillImage tall = source;
    tall.width = 2;
    tall.height = 16;
    tall.rgba.assign(2 * 16 * 4, 255);
    Expect(Luma(ShadeCropFill(settings, geometry, field, 0, native.left + 0.02, 0.0, &tall)) == 0.0 &&
               Luma(ShadeCropFill(settings, geometry, field, 0, 0.0, kept.up + 0.05, &tall)) > 0.99,
           "A contained picture leaves the field beside it black");
    std::error_code removed;
    std::filesystem::remove_all(folder, removed);
}

void TestRaster() {
    const CropFillGeometry geometry = Geometry(10.0, 20.0, 15.0, 0.0);
    const CropFillSettings settings = Settings(CropFillStyle::kHelmet, 20.0);
    constexpr int width = 96, height = 64;
    const CropFillBitmap rgba = RasterizeCropFill(settings, geometry, nullptr, width, height, true);
    const CropFillBitmap bgra = RasterizeCropFill(settings, geometry, nullptr, width, height, false);
    Expect(rgba.eye_width == width && rgba.eye_height == height &&
               rgba.pixels.size() == static_cast<std::size_t>(width) * 2 * height && bgra.pixels.size() == rgba.pixels.size(),
           "The bitmap holds both eyes side by side");
    const CropFillField field = CropFillCombinedField(geometry);
    bool matches = true, swapped = true, premultiplied = true, edge_clear = true;
    int inside_clear = 0, inside = 0, outside_opaque = 0, outside_lit = 0, partial = 0;
    for (std::uint32_t eye = 0; eye < 2; ++eye) {
        const CropFillRect native = CropFillNativeRect(geometry.eyes[eye]);
        const CropFillRect kept = CropFillKeptRect(geometry.eyes[eye]);
        const double step_x = (native.right - native.left) / width, step_y = (native.up - native.down) / height;
        for (int row = 0; row < height; ++row) {
            for (int column = 0; column < width; ++column) {
                const std::uint32_t pixel = rgba.pixels[static_cast<std::size_t>(row) * width * 2 + eye * width + column];
                const std::uint32_t other = bgra.pixels[static_cast<std::size_t>(row) * width * 2 + eye * width + column];
                swapped = swapped && (pixel & 0xFF) == ((other >> 16) & 0xFF) && ((pixel >> 16) & 0xFF) == (other & 0xFF) &&
                          ((pixel >> 8) & 0xFF) == ((other >> 8) & 0xFF) && (pixel >> 24) == (other >> 24);
                // The texel's centre in the eye's tangent space: column 0 at
                // the left edge, row 0 at the top (the upper angle).
                const double x = native.left + (column + 0.5) / width * (native.right - native.left);
                const double y = native.up - (row + 0.5) / height * (native.up - native.down);
                // How many texels outside the game's image it lies.
                const double out = std::max(std::max({kept.left - x, x - kept.right, 0.0}) / step_x,
                                            std::max({kept.down - y, y - kept.up, 0.0}) / step_y);
                const std::uint32_t alpha = pixel >> 24;
                if (out <= 1.0) {
                    // The game's image, and every texel a filtered sample of
                    // its edge reaches: nothing of the fill.
                    if (out <= 0.0) {
                        ++inside;
                        inside_clear += pixel == 0;
                    }
                    edge_clear = edge_clear && pixel == 0;
                } else if (out >= 2.0) {
                    outside_opaque += alpha == 0xFF;
                    outside_lit += (pixel & 0xFFFFFF) != 0;
                    const CropFillColor color = ShadeCropFill(settings, geometry, field, eye, x, y, nullptr);
                    matches = matches && alpha == 0xFF &&
                              (pixel & 0xFF) == static_cast<std::uint32_t>(std::lround(color.red * 255.0)) &&
                              ((pixel >> 8) & 0xFF) == static_cast<std::uint32_t>(std::lround(color.green * 255.0));
                } else {
                    ++partial;
                    const double coverage = CropFillCoverage(out);
                    const CropFillColor color = ShadeCropFill(settings, geometry, field, eye, x, y, nullptr);
                    const auto linear = [](double v) { return v <= 0.04045 ? v / 12.92 : std::pow((v + 0.055) / 1.055, 2.4); };
                    const auto encoded = [](double v) { return v <= 0.0031308 ? v * 12.92 : 1.055 * std::pow(v, 1.0 / 2.4) - 0.055; };
                    const double red = encoded(linear(color.red) * coverage);
                    premultiplied = premultiplied && std::abs(static_cast<int>(alpha) - std::lround(coverage * 255.0)) <= 1 &&
                                    std::abs(static_cast<int>(pixel & 0xFF) - std::lround(red * 255.0)) <= 1;
                }
            }
        }
    }
    Expect(CropFillCoverage(0.0) == 0.0 && CropFillCoverage(1.0) == 0.0 && CropFillCoverage(1.5) == 0.5 &&
               CropFillCoverage(2.0) == 1.0 && CropFillCoverage(50.0) == 1.0,
           "The picture covers nothing up to a texel outside the game's image and everything from two");
    Expect(inside > 0 && inside == inside_clear, "The game's part of each eye is transparent: an opening in the picture");
    Expect(edge_clear, "No texel a sample of the game's image can reach covers any of it");
    Expect(matches && outside_opaque > width,
           "In the margins each texel is opaque and the picture at its centre, linear in tangent space, row 0 at the top");
    Expect(partial > 0 && premultiplied,
           "The opening's edge is one texel of partial cover, its colour premultiplied in linear light");
    Expect(swapped, "A BGRA swapchain gets red and blue the other way round, alpha the same");
    Expect(outside_lit > width, "The cut margins are drawn");
    // The outer cut is on the left of the left eye and the right of the right eye.
    const auto lit = [&](int column) { return (rgba.pixels[static_cast<std::size_t>(height / 2) * width * 2 + column] & 0xFFFFFF) != 0; };
    Expect(lit(width / 20) && !lit(width - 1 - width / 20) && !lit(width + width / 20) && lit(2 * width - 1 - width / 20),
           "The left half is the left eye's picture, the right half the right eye's");
    // The top cut (10%) is drawn at the top rows, the bottom cut (20%) at the bottom.
    const auto row_lit = [&](int row) { return (rgba.pixels[static_cast<std::size_t>(row) * width * 2 + width / 2] & 0xFFFFFF) != 0; };
    Expect(row_lit(height / 20) && !row_lit(height / 5) && row_lit(height - 1 - height / 10) && !row_lit(height - 1 - height / 4),
           "Row 0 is the top of the field of view");
    Expect(RasterizeCropFill(settings, geometry, nullptr, 0, 10, true).pixels.empty(), "No size, no bitmap");
    CropFillGeometry degenerate = geometry;
    degenerate.eyes[0].native = {};
    const CropFillBitmap partial_eye = RasterizeCropFill(settings, degenerate, nullptr, 8, 8, true);
    Expect(partial_eye.pixels.size() == 128 && partial_eye.pixels[0] == 0,
           "An eye without a field of view stays transparent: it covers nothing of the game's image");
}

// ---- The renderer against a stand-in runtime ----

const XrSession kSession = reinterpret_cast<XrSession>(std::uintptr_t{0x51});
const XrSwapchain kSwapchain = reinterpret_cast<XrSwapchain>(std::uintptr_t{0x71});
const XrSpace kViewSpace = reinterpret_cast<XrSpace>(std::uintptr_t{0x81});
const XrSwapchain kGameSwapchain = reinterpret_cast<XrSwapchain>(std::uintptr_t{0x91});
const XrSpace kGameSpace = reinterpret_cast<XrSpace>(std::uintptr_t{0xA1});
constexpr std::int64_t kRgbaSrgb = 29, kBgraSrgb = 91; // DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, B8G8R8A8_UNORM_SRGB
constexpr int kEye = 64;

struct Runtime {
    int formats{0}, creates{0}, acquires{0}, waits{0}, releases{0}, destroys{0}, spaces{0}, space_destroys{0},
        locates{0};
    XrSwapchainCreateInfo created{};
    int timeouts{0};
    // Direct3D 11 with multithread protection: whether each image was
    // acquired (its copy follows) with the device's lock held by the caller.
    ID3D11Multithread* device_lock{nullptr};
    int acquired_locked{0}, acquired_unlocked{0};
    bool pose_valid{true};
    XrFovf fovs[2] = {{-0.95f, 0.80f, 0.85f, -0.90f}, {-0.80f, 0.95f, 0.85f, -0.90f}};
    XrPosef poses[2] = {{{0.0f, 0.0871557f, 0.0f, 0.9961947f}, {-0.032f, 0.0f, 0.0f}},
                        {{0.0f, -0.0871557f, 0.0f, 0.9961947f}, {0.032f, 0.0f, 0.0f}}};
    XrSpace located_in{XR_NULL_HANDLE};
    XrTime located_at{0};
    std::vector<ComPtr<ID3D11Texture2D>> textures; // d3d11 only
    ID3D11Device* device{nullptr};
};
Runtime g_runtime;

XrResult XRAPI_PTR Formats(XrSession, std::uint32_t capacity, std::uint32_t* count, std::int64_t* formats) {
    ++g_runtime.formats;
    *count = 3;
    if (capacity >= 3) {
        formats[0] = 10; // a float format the fill does not draw
        formats[1] = kRgbaSrgb;
        formats[2] = kBgraSrgb;
    }
    return XR_SUCCESS;
}
XrResult XRAPI_PTR Create(XrSession, const XrSwapchainCreateInfo* info, XrSwapchain* swapchain) {
    ++g_runtime.creates;
    g_runtime.created = *info;
    if (g_runtime.device) {
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = info->width;
        desc.Height = info->height;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = static_cast<DXGI_FORMAT>(info->format);
        desc.SampleDesc.Count = 1;
        desc.BindFlags = D3D11_BIND_RENDER_TARGET;
        const std::vector<std::uint32_t> old(static_cast<std::size_t>(info->width) * info->height, 0xffff00ffu);
        const D3D11_SUBRESOURCE_DATA initial{old.data(), info->width * 4, 0};
        for (int i = 0; i < 3; ++i) {
            ComPtr<ID3D11Texture2D> texture;
            Expect(SUCCEEDED(g_runtime.device->CreateTexture2D(&desc, &initial, &texture)), "A WARP texture is made");
            g_runtime.textures.push_back(texture);
        }
    }
    *swapchain = kSwapchain;
    return XR_SUCCESS;
}
XrResult XRAPI_PTR Images(XrSwapchain, std::uint32_t capacity, std::uint32_t* count, XrSwapchainImageBaseHeader* images) {
    *count = 3;
    if (capacity && g_runtime.device) {
        for (std::size_t i = 0; i < 3; ++i) {
            reinterpret_cast<XrSwapchainImageD3D11KHR*>(images)[i].texture = g_runtime.textures[i].Get();
        }
    }
    return XR_SUCCESS;
}
XrResult XRAPI_PTR Acquire(XrSwapchain, const XrSwapchainImageAcquireInfo*, std::uint32_t* index) {
    *index = static_cast<std::uint32_t>(g_runtime.acquires++ % 3);
    if (g_runtime.device_lock) {
        // Another thread gets the device's lock only if this one does not hold it.
        // (It gets the lock when this thread lets go; nothing waits for it,
        // so what it writes is its own to keep alive.)
        auto entered = std::make_shared<std::atomic<bool>>(false);
        ID3D11Multithread* lock = g_runtime.device_lock;
        lock->AddRef();
        std::thread([entered, lock] {
            lock->Enter();
            entered->store(true);
            lock->Leave();
            lock->Release();
        }).detach();
        std::this_thread::sleep_for(std::chrono::milliseconds(40));
        ++(entered->load() ? g_runtime.acquired_unlocked : g_runtime.acquired_locked);
    }
    return XR_SUCCESS;
}
XrResult XRAPI_PTR Wait(XrSwapchain, const XrSwapchainImageWaitInfo* info) {
    ++g_runtime.waits;
    Expect(info->timeout == 0, "The fill never waits for a swapchain image on the frame's thread");
    if (g_runtime.timeouts > 0) {
        --g_runtime.timeouts;
        return XR_TIMEOUT_EXPIRED;
    }
    return XR_SUCCESS;
}
XrResult XRAPI_PTR Release(XrSwapchain, const XrSwapchainImageReleaseInfo*) {
    ++g_runtime.releases;
    return XR_SUCCESS;
}
XrResult XRAPI_PTR Destroy(XrSwapchain) {
    ++g_runtime.destroys;
    g_runtime.textures.clear();
    return XR_SUCCESS;
}
XrResult XRAPI_PTR Space(XrSession, const XrReferenceSpaceCreateInfo* info, XrSpace* space) {
    ++g_runtime.spaces;
    Expect(info->referenceSpaceType == XR_REFERENCE_SPACE_TYPE_VIEW && info->poseInReferenceSpace.orientation.w == 1.0f,
           "The fill's space is the VIEW space itself");
    *space = kViewSpace;
    return XR_SUCCESS;
}
XrResult XRAPI_PTR DestroySpace(XrSpace) {
    ++g_runtime.space_destroys;
    return XR_SUCCESS;
}
XrResult XRAPI_CALL LocateViews(XrSession, const XrViewLocateInfo* info, XrViewState* state, std::uint32_t capacity,
                                std::uint32_t* count, XrView* views) {
    ++g_runtime.locates;
    g_runtime.located_in = info->space;
    g_runtime.located_at = info->displayTime;
    Expect(info->viewConfigurationType == XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO && capacity == 2,
           "The fill locates the two stereo views");
    *count = 2;
    state->viewStateFlags = g_runtime.pose_valid ? XR_VIEW_STATE_ORIENTATION_VALID_BIT | XR_VIEW_STATE_POSITION_VALID_BIT : 0;
    if (!g_runtime.pose_valid) {
        return XR_SUCCESS; // the views left as they were, as PimaxXR does
    }
    for (int i = 0; i < 2; ++i) {
        views[i].fov = g_runtime.fovs[i];
        views[i].pose = g_runtime.poses[i];
    }
    return XR_SUCCESS;
}

OsdDispatch Api() {
    OsdDispatch api{};
    api.formats = Formats;
    api.create = Create;
    api.images = Images;
    api.acquire = Acquire;
    api.wait = Wait;
    api.release = Release;
    api.destroy = Destroy;
    api.create_space = Space;
    api.destroy_space = DestroySpace;
    return api;
}

// The upload path stood in: what was copied where.
struct Uploads {
    int count{0}, busy{0};
    std::uint32_t index{0};
    int rows{0};
    std::vector<std::uint32_t> pixels;
    std::thread::id thread;
    bool rgba{false};
};
Uploads g_uploads;

class StandInGraphics final : public OsdGraphics {
  public:
    const char* Name() const override { return "Stand-in"; }
    std::vector<std::int64_t> Formats() const override { return {kBgraSrgb, kRgbaSrgb}; }
    bool Rgba(std::int64_t format) const override { return (g_uploads.rgba = format == kRgbaSrgb); }
    bool Images(XrSwapchain, const OsdDispatch&, std::string&) override { return true; }
    OsdUpload Upload(std::uint32_t, const OsdBitmap&, std::string& error) override {
        error = "the OSD's bitmap is not the fill's";
        return OsdUpload::Failed;
    }
    OsdUpload UploadRows(std::uint32_t index, const std::uint32_t* pixels, int rows, std::string&) override {
        if (g_uploads.busy > 0) {
            --g_uploads.busy;
            return OsdUpload::Busy;
        }
        ++g_uploads.count;
        g_uploads.index = index;
        g_uploads.rows = rows;
        g_uploads.pixels.assign(pixels, pixels + static_cast<std::size_t>(TextureWidth()) * rows);
        g_uploads.thread = std::this_thread::get_id();
        return OsdUpload::Complete;
    }
    void Reset() override {}
};

// The game's frame: one stereo projection.
struct GameFrame {
    XrCompositionLayerProjectionView views[2]{};
    XrCompositionLayerProjection projection{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    const XrCompositionLayerBaseHeader* layers[1]{};
    XrFrameEndInfo info{XR_TYPE_FRAME_END_INFO};
    explicit GameFrame(XrTime time = 1000) {
        for (int i = 0; i < 2; ++i) {
            XrCompositionLayerProjectionView& view = views[i];
            view.type = XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW;
            // The head somewhere in the game's space, turning with time: the
            // eyes as the game rendered this frame.
            const float yaw = static_cast<float>(time % 1000) * 0.001f;
            view.pose.orientation = {0.0f, std::sin(yaw / 2.0f), 0.0f, std::cos(yaw / 2.0f)};
            view.pose.position = {i == 0 ? -0.032f : 0.032f, 1.6f, static_cast<float>(time) * 1e-4f};
            view.fov = {-0.7f, 0.6f, 0.6f, -0.6f}; // the cropped one
            view.subImage.swapchain = kGameSwapchain;
        }
        projection.space = kGameSpace;
        projection.viewCount = 2;
        projection.views = views;
        layers[0] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&projection);
        info.displayTime = time;
        info.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
        info.layerCount = 1;
        info.layers = layers;
    }
};

CropFillState State(CropFillStyle style = CropFillStyle::kHelmet) {
    CropFillState state;
    state.active = true;
    state.settings = Settings(style, 20.0);
    state.crop.top = 10.0;
    state.crop.bottom = 20.0;
    state.crop.outer = 15.0;
    return state;
}

void Start(CropFillRenderer& renderer, std::uint32_t max_layers = 16) {
    g_runtime = {};
    g_uploads = {};
    renderer.SetEyeSize(kEye, kEye);
    // Every change is drawn at once (the pacing of redraws has its own test).
    renderer.SetRedrawInterval(std::chrono::milliseconds(0));
    renderer.Initialize(kSession, std::make_unique<StandInGraphics>(), "", max_layers, Api(), LocateViews, nullptr);
}

// Ends frames until the fill's layer is in one (its picture is drawn on
// another thread), at most five seconds.
const XrCompositionLayerProjection* Shown(CropFillRenderer& renderer, XrTime& time, int* frames_without = nullptr,
                                          GameFrame* shown_in = nullptr) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    for (;;) {
        const GameFrame frame(time += 11);
        if (const XrCompositionLayerBaseHeader* layer = renderer.Layer(frame.info, true, 0)) {
            if (shown_in) *shown_in = frame;
            return reinterpret_cast<const XrCompositionLayerProjection*>(layer);
        }
        if (frames_without) {
            ++*frames_without;
        }
        Expect(std::chrono::steady_clock::now() < deadline, "The fill's layer never came");
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

// The same until `done`, the layer staying in every frame meanwhile.
void ShownUntil(CropFillRenderer& renderer, XrTime& time, const std::function<bool()>& done, const std::string& what) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!done()) {
        const GameFrame frame(time += 11);
        Expect(renderer.Layer(frame.info, true, 0) != nullptr, what + ": the layer left a frame meanwhile");
        Expect(std::chrono::steady_clock::now() < deadline, what + " never happened");
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

void TestRendererSubmitsAProjectionOverTheGames() {
    CropFillRenderer renderer;
    Start(renderer);
    XrTime time = 1000;
    const GameFrame idle(time);
    Expect(renderer.Layer(idle.info, true, 0) == nullptr && g_runtime.creates == 0 && g_runtime.locates == 0 &&
               g_runtime.formats == 0,
           "A fill that is off makes no layer and no runtime call");
    Expect(!renderer.Status().active && renderer.Status().available, "Its status says it is off");

    renderer.Configure(State());
    int frames_without = 0;
    GameFrame shown_in;
    const XrCompositionLayerProjection* layer = Shown(renderer, time, &frames_without, &shown_in);
    Expect(layer->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION && layer->next == nullptr,
           "The fill is a projection layer with nothing chained (no depth)");
    Expect(layer->layerFlags == XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT,
           "It is blended over the game's image by its own alpha, premultiplied (no other flag)");
    Expect(layer->space == kGameSpace && g_runtime.located_in == kViewSpace,
           "It is in the game's projection's own space (its eyes' fields of view were located in VIEW)");
    Expect(layer->viewCount == 2, "It has the two stereo views");
    for (std::uint32_t i = 0; i < 2; ++i) {
        const XrCompositionLayerProjectionView& view = layer->views[i];
        Expect(view.type == XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW && view.next == nullptr,
               "Its views carry no depth");
        Expect(std::memcmp(&view.fov, &g_runtime.fovs[i], sizeof(XrFovf)) == 0,
               "Each view has the runtime's own, uncropped field of view");
        Expect(std::memcmp(&view.pose, &shown_in.views[i].pose, sizeof(XrPosef)) == 0,
               "Each view has the pose of the game's own view of that frame: the two are reprojected alike");
        Expect(view.subImage.swapchain == kSwapchain && view.subImage.imageArrayIndex == 0 &&
                   view.subImage.imageRect.offset.x == static_cast<int>(i) * kEye && view.subImage.imageRect.offset.y == 0 &&
                   view.subImage.imageRect.extent.width == kEye && view.subImage.imageRect.extent.height == kEye,
               "The eyes are the two halves of one image of VectorXR's own swapchain");
    }
    Expect(g_runtime.creates == 1 && g_runtime.created.width == 2 * kEye && g_runtime.created.height == kEye &&
               g_runtime.created.format == kRgbaSrgb && g_runtime.created.arraySize == 1 &&
               g_runtime.created.sampleCount == 1 && g_runtime.created.mipCount == 1 &&
               (g_runtime.created.usageFlags & XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT) != 0,
           "One swapchain, both eyes wide, in the runtime's first sRGB format the fill writes");
    Expect(g_runtime.acquires == 1 && g_runtime.waits == 1 && g_runtime.releases == 1 && g_uploads.count == 1 &&
               g_uploads.rows == kEye && g_uploads.index == 0 && g_uploads.thread == std::this_thread::get_id(),
           "The picture went up once, on the thread that ends frames");
    Expect(frames_without >= 1, "The first frames go on without the fill while it is drawn on another thread");
    // What went up is the picture for the located eyes and the latched crop.
    CropFillGeometry geometry;
    for (std::uint32_t i = 0; i < 2; ++i) {
        geometry.eyes[i].native = {g_runtime.fovs[i].angleLeft, g_runtime.fovs[i].angleRight, g_runtime.fovs[i].angleUp,
                                   g_runtime.fovs[i].angleDown};
        geometry.eyes[i].crop = CropFractionsForEye(State().crop, i);
        geometry.eyes[i].orientation_y = g_runtime.poses[i].orientation.y;
        geometry.eyes[i].orientation_w = g_runtime.poses[i].orientation.w;
    }
    const CropFillBitmap expected = RasterizeCropFill(State().settings, geometry, nullptr, kEye, kEye, g_uploads.rgba);
    Expect(g_uploads.rgba && g_uploads.pixels == expected.pixels,
           "The picture is the one for the runtime's fields of view, the eyes' cant and the game's crop");

    // Steady state: nothing is drawn, copied or acquired again, and the eyes
    // are located only now and then.
    const int locates = g_runtime.locates;
    bool follows = true;
    for (int i = 0; i < 400; ++i) {
        const GameFrame frame(time += 11);
        std::uint32_t after = 99;
        const auto* now =
            reinterpret_cast<const XrCompositionLayerProjection*>(renderer.Layer(frame.info, true, 0, &after));
        Expect(now != nullptr, "The fill stays in every frame");
        follows = follows && after == 0 && now->space == frame.projection.space &&
                  std::memcmp(&now->views[0].pose, &frame.views[0].pose, sizeof(XrPosef)) == 0 &&
                  std::memcmp(&now->views[1].pose, &frame.views[1].pose, sizeof(XrPosef)) == 0 &&
                  std::memcmp(&now->views[0].fov, &g_runtime.fovs[0], sizeof(XrFovf)) == 0;
    }
    Expect(follows, "In every frame it takes that frame's space and eye poses (a generated frame's too), and goes "
                    "right after the game's projection");
    {
        // The game's projection is not the frame's first layer: after it, wherever it is.
        GameFrame frame(time += 11);
        XrCompositionLayerQuad quad{XR_TYPE_COMPOSITION_LAYER_QUAD};
        const XrCompositionLayerBaseHeader* layers[3] = {reinterpret_cast<const XrCompositionLayerBaseHeader*>(&quad),
                                                         frame.layers[0],
                                                         reinterpret_cast<const XrCompositionLayerBaseHeader*>(&quad)};
        frame.info.layers = layers;
        frame.info.layerCount = 3;
        std::uint32_t after = 99;
        Expect(renderer.Layer(frame.info, true, 0, &after) != nullptr && after == 1,
               "It goes right after the game's stereo projection, under the game's later layers");
    }
    Expect(g_runtime.acquires == 1 && g_runtime.releases == 1 && g_uploads.count == 1 && g_runtime.creates == 1 &&
               g_runtime.spaces == 1,
           "A static picture costs no upload and no swapchain call per frame: the last released image is shown");
    Expect(g_runtime.locates - locates >= 3 && g_runtime.locates - locates <= 6,
           "The eyes are located a few times in 400 frames, not in each");
    const CropFillStatus status = renderer.Status();
    Expect(status.shown && status.active && status.uploads == 1 && status.rasters == 1 && status.frames >= 401,
           "The status counts one drawing, one upload and the frames shown");

    renderer.Shutdown();
    Expect(g_runtime.destroys == 1 && g_runtime.space_destroys == 1, "Shutdown destroys the swapchain and the space");
    const GameFrame after(time += 11);
    Expect(renderer.Layer(after.info, true, 0) == nullptr, "After the session's end there is no layer");
}

void TestRendererFollowsSettingsAndTheHeadset() {
    CropFillRenderer renderer;
    Start(renderer);
    XrTime time = 1000;
    CropFillState state = State();
    renderer.Configure(state);
    Shown(renderer, time);
    const std::vector<std::uint32_t> first = g_uploads.pixels;

    // The same settings again: nothing happens.
    renderer.Configure(state);
    for (int i = 0; i < 50; ++i) {
        const GameFrame frame(time += 11);
        renderer.Layer(frame.info, true, 0);
    }
    Expect(g_uploads.count == 1, "Unchanged settings are not drawn again");

    // A changed setting is drawn and copied once more, live, the old picture
    // shown until the new one is up.
    state.settings.tint = 0x3060FF;
    renderer.Configure(state);
    ShownUntil(renderer, time, [] { return g_uploads.count == 2; }, "The changed tint's picture");
    Expect(g_uploads.pixels != first && g_runtime.acquires == 2 && g_runtime.releases == 2 && g_runtime.creates == 1,
           "A changed tint goes up as a new picture in the same swapchain");

    // Corner rounding is live as the other fill settings are, and back at 0
    // the picture is the one from before it.
    const std::vector<std::uint32_t> square = g_uploads.pixels;
    state.settings.rounding = 60.0;
    renderer.Configure(state);
    ShownUntil(renderer, time, [] { return g_uploads.count == 3; }, "The rounded picture");
    Expect(g_uploads.pixels != square && g_runtime.creates == 1, "A changed corner rounding goes up as a new picture");
    state.settings.rounding = 0.0;
    renderer.Configure(state);
    ShownUntil(renderer, time, [] { return g_uploads.count == 4; }, "The square picture again");
    Expect(g_uploads.pixels == square, "Rounding 0 again is the picture from before");

    // A new field of view from the runtime: located at its next look, drawn
    // again, and the layer's field of view changes with the picture, not before.
    const XrFovf old_fov = g_runtime.fovs[0];
    g_runtime.fovs[0].angleLeft = -1.05f;
    bool early = false;
    ShownUntil(
        renderer, time,
        [&] {
            const GameFrame frame(time += 11);
            const auto* layer = reinterpret_cast<const XrCompositionLayerProjection*>(renderer.Layer(frame.info, true, 0));
            if (layer && g_uploads.count == 4 && layer->views[0].fov.angleLeft != old_fov.angleLeft) {
                early = true;
            }
            return g_uploads.count == 5;
        },
        "The new field of view's picture");
    const GameFrame frame(time += 11);
    const auto* layer = reinterpret_cast<const XrCompositionLayerProjection*>(renderer.Layer(frame.info, true, 0));
    Expect(!early && layer && layer->views[0].fov.angleLeft == -1.05f,
           "The layer takes a new field of view when its picture is in the swapchain");

    // Turned off: gone at once, nothing destroyed; on again: shown at once.
    state.active = false;
    renderer.Configure(state);
    const GameFrame off(time += 11);
    Expect(renderer.Layer(off.info, true, 0) == nullptr && g_runtime.destroys == 0, "Turned off, the layer is gone");
    state.active = true;
    renderer.Configure(state);
    const GameFrame on(time += 11);
    Expect(renderer.Layer(on.info, true, 0) != nullptr && g_uploads.count == 5,
           "Turned on again, the picture already up is shown without another drawing");
}

void TestRendererLeavesFramesItDoesNotBelongIn() {
    CropFillRenderer renderer;
    Start(renderer, 3);
    XrTime time = 1000;
    renderer.Configure(State());
    Shown(renderer, time);
    GameFrame frame(time += 11);
    Expect(renderer.Layer(frame.info, false, 0) == nullptr, "No fill in a frame the runtime said not to render");
    frame.info.layerCount = 0;
    Expect(renderer.Layer(frame.info, true, 0) == nullptr, "No fill in a frame without layers");
    frame.info.layerCount = 1;
    frame.projection.viewCount = 4;
    Expect(renderer.Layer(frame.info, true, 0) == nullptr, "No fill under a projection that is not stereo");
    frame.projection.viewCount = 2;
    frame.projection.space = XR_NULL_HANDLE;
    Expect(renderer.Layer(frame.info, true, 0) == nullptr, "No fill around a projection that names no space");
    frame.projection.space = kGameSpace;
    // Passthrough: the margins are the room, which an opaque picture would hide.
    for (const XrEnvironmentBlendMode mode :
         {XR_ENVIRONMENT_BLEND_MODE_ALPHA_BLEND, XR_ENVIRONMENT_BLEND_MODE_ADDITIVE}) {
        frame.info.environmentBlendMode = mode;
        Expect(renderer.Layer(frame.info, true, 0) == nullptr && !renderer.Status().shown,
               "No fill in a frame that blends with the room");
    }
    frame.info.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    Expect(renderer.Layer(frame.info, true, 0) != nullptr, "An opaque frame gets it again");
    XrCompositionLayerQuad quad{XR_TYPE_COMPOSITION_LAYER_QUAD};
    const XrCompositionLayerBaseHeader* only_quad[1] = {reinterpret_cast<const XrCompositionLayerBaseHeader*>(&quad)};
    frame.info.layers = only_quad;
    Expect(renderer.Layer(frame.info, true, 0) == nullptr, "No fill under a frame of quads alone (a loading screen)");
    frame.info.layers = frame.layers;
    Expect(renderer.Layer(frame.info, true, 1) != nullptr, "With the OSD too, three layers fit a runtime that takes three");
    Expect(renderer.Layer(frame.info, true, 2) == nullptr, "The fill gives way at the runtime's layer limit");
    const XrCompositionLayerBaseHeader* three[3] = {frame.layers[0], only_quad[0], only_quad[0]};
    frame.info.layers = three;
    frame.info.layerCount = 3;
    Expect(renderer.Layer(frame.info, true, 0) == nullptr, "A game that fills the limit itself gets no fill");

    // No pose yet: nothing is drawn for eyes the runtime has not written.
    CropFillRenderer early;
    Start(early);
    g_runtime.pose_valid = false;
    early.Configure(State());
    for (int i = 0; i < 20; ++i) {
        const GameFrame waiting(time += 11);
        Expect(early.Layer(waiting.info, true, 0) == nullptr, "No fill before the runtime locates the eyes");
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    Expect(g_uploads.count == 0 && g_runtime.locates == 20, "It asks again each frame until the eyes are located");
    g_runtime.pose_valid = true;
    Shown(early, time);
    Expect(g_uploads.count == 1, "With the eyes located the fill is drawn and shown");

    // A graphics API without an upload path.
    CropFillRenderer none;
    g_runtime = {};
    none.Initialize(kSession, nullptr, "OSD requires Direct3D 11, Direct3D 12, or Vulkan", 16, Api(), LocateViews, nullptr);
    none.Configure(State());
    const GameFrame unsupported(time += 11);
    Expect(none.Layer(unsupported.info, true, 0) == nullptr && g_runtime.creates == 0 && !none.Status().available,
           "A session on another graphics API gets no fill and no swapchain");
}

void TestRendererWaitsWithoutBlocking() {
    CropFillRenderer renderer;
    Start(renderer);
    XrTime time = 1000;
    g_runtime.timeouts = 3;
    g_uploads.busy = 2;
    renderer.Configure(State());
    Shown(renderer, time);
    Expect(g_runtime.acquires == 1 && g_runtime.waits == 4 && g_runtime.releases == 1 && g_uploads.count == 1,
           "An image in use and a copy still running are tried again next frame, on the image already acquired");
}

void TestRendererPictureFromAPng() {
    CropFillRenderer renderer;
    Start(renderer);
    XrTime time = 1000;
    std::atomic<int> loads{0};
    std::thread::id loader_thread;
    renderer.SetImageLoader([&](const std::string& path, CropFillImage& image, std::string& error) {
        ++loads;
        loader_thread = std::this_thread::get_id();
        if (path != "C:\\pictures\\helmet.png") {
            error = "no such file";
            return false;
        }
        image.width = 2;
        image.height = 2;
        image.rgba.assign(16, 255);
        image.rgba[1] = image.rgba[2] = 0; // one red texel
        return true;
    });
    CropFillState state = State(CropFillStyle::kImage);
    state.settings.softness = 0.0;
    renderer.Configure(state);
    for (int i = 0; i < 200 && loads.load() == 0; ++i) {
        const GameFrame frame(time += 11);
        Expect(renderer.Layer(frame.info, true, 0) == nullptr, "No fill without a picture chosen");
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    Expect(loads.load() == 0 && g_uploads.count == 0, "An image fill without a path loads nothing and shows nothing");

    state.settings.image_path = "C:\\pictures\\missing.png";
    renderer.Configure(state);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (loads.load() == 0) {
        const GameFrame frame(time += 11);
        Expect(renderer.Layer(frame.info, true, 0) == nullptr, "No fill while a picture cannot be read");
        Expect(std::chrono::steady_clock::now() < deadline, "The PNG was never asked for");
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    for (int i = 0; i < 50; ++i) {
        const GameFrame frame(time += 11);
        Expect(renderer.Layer(frame.info, true, 0) == nullptr, "An unreadable PNG leaves the cut area black");
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    Expect(loads.load() == 1 && g_uploads.count == 0, "An unreadable PNG is read once, not every frame");

    state.settings.image_path = "C:\\pictures\\helmet.png";
    renderer.Configure(state);
    Shown(renderer, time);
    Expect(loads.load() == 2 && loader_thread != std::this_thread::get_id(),
           "The PNG is read on the drawing thread, never the frame's");
    // The picture's top left texel is red: the top left of the left eye.
    const std::uint32_t corner = g_uploads.pixels[0];
    Expect(g_uploads.count == 1 && (corner & 0xFF) == 0xFF && ((corner >> 8) & 0xFFFF) == 0 && (corner >> 24) == 0xFF,
           "The PNG is in the picture that went up");
}

// Whatever the drawing thread's work throws stays on it: the fill is not
// shown, the game goes on, and the next settings are drawn.
void TestRendererSurvivesADrawingThatThrows() {
    CropFillRenderer renderer;
    Start(renderer);
    XrTime time = 1000;
    std::atomic<int> loads{0};
    renderer.SetImageLoader([&](const std::string& path, CropFillImage&, std::string&) -> bool {
        const int load = ++loads;
        if (load == 1) throw std::filesystem::filesystem_error(path, std::make_error_code(std::errc::invalid_argument));
        if (load == 2) throw std::bad_alloc();
        throw 7;
    });
    CropFillState state = State(CropFillStyle::kImage);
    for (int attempt = 1; attempt <= 3; ++attempt) {
        state.settings.image_path = "C:\\pictures\\bad" + std::to_string(attempt) + ".png";
        renderer.Configure(state);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (loads.load() < attempt) {
            const GameFrame frame(time += 11);
            Expect(renderer.Layer(frame.info, true, 0) == nullptr, "No fill while its picture is being read");
            Expect(std::chrono::steady_clock::now() < deadline, "The PNG was never asked for");
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        for (int i = 0; i < 30; ++i) {
            const GameFrame frame(time += 11);
            Expect(renderer.Layer(frame.info, true, 0) == nullptr,
                   "A drawing that threw leaves the cut area black, and the process alive");
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
    Expect(g_uploads.count == 0, "Nothing half drawn went up");
    // The drawing thread is still there for a picture that can be drawn.
    renderer.Configure(State());
    Shown(renderer, time);
    Expect(g_uploads.count == 1, "The next settings are drawn and shown");
}

// A frame the runtime refuses with the fill in it is submitted once more
// without it: the fill is blamed only when that frame is then accepted.
void TestRendererStopsForARuntimeThatRefusesIt() {
    CropFillRenderer renderer;
    Start(renderer);
    XrTime time = 1000;
    renderer.Configure(State());
    Shown(renderer, time);
    Expect(!renderer.SubmissionResult(XR_SUCCESS), "An accepted frame needs nothing");
    for (const XrResult pacing : {XR_ERROR_TIME_INVALID, XR_ERROR_CALL_ORDER_INVALID, XR_ERROR_SESSION_NOT_RUNNING,
                                  XR_ERROR_SESSION_LOST, XR_ERROR_INSTANCE_LOST}) {
        Expect(!renderer.SubmissionResult(pacing),
               "A frame refused for its time or order, or a lost session, is not submitted again");
    }
    const GameFrame still(time += 11);
    Expect(renderer.Layer(still.info, true, 0) != nullptr, "...and keeps the fill");
    for (const XrResult layer : {XR_ERROR_LAYER_INVALID, XR_ERROR_LAYER_LIMIT_EXCEEDED, XR_ERROR_SWAPCHAIN_RECT_INVALID,
                                 XR_ERROR_POSE_INVALID, XR_ERROR_VALIDATION_FAILURE, XR_ERROR_RUNTIME_FAILURE}) {
        Expect(renderer.SubmissionResult(layer), "A refusal the fill may have caused asks for the frame without it");
    }

    // Refused with it and without it: the game's own frame. The fill is not
    // blamed; it stays out (no frame is submitted twice again) until the
    // runtime takes a frame, then comes back.
    renderer.RetryResult(XR_ERROR_POSE_INVALID, XR_ERROR_POSE_INVALID);
    const GameFrame held(time += 11);
    Expect(renderer.Layer(held.info, true, 0) == nullptr && !renderer.Status().shown,
           "A frame refused with and without the fill takes it out for now");
    renderer.SubmittedWithout(XR_ERROR_POSE_INVALID);
    Expect(renderer.Layer(held.info, true, 0) == nullptr, "It stays out while the runtime refuses the game's frames");
    renderer.SubmittedWithout(XR_SUCCESS);
    const GameFrame back(time += 11);
    Expect(renderer.Layer(back.info, true, 0) != nullptr && g_runtime.destroys == 0 && g_uploads.count == 1,
           "Once a frame is accepted the fill is back, the same picture: it was never the cause");

    // Refused with it, accepted without: the runtime refuses the fill.
    renderer.RetryResult(XR_ERROR_LAYER_INVALID, XR_SUCCESS);
    const GameFrame after(time += 11);
    Expect(renderer.Layer(after.info, true, 0) == nullptr && !renderer.Status().shown &&
               renderer.Status().message.find("accepted without it") != std::string::npos,
           "A runtime that takes the frame only without the fill never gets it again: " + renderer.Status().message);
    renderer.SubmittedWithout(XR_SUCCESS);
    CropFillState state = State();
    state.active = false;
    renderer.Configure(state);
    state.active = true;
    renderer.Configure(state);
    Expect(renderer.Layer(after.info, true, 0) == nullptr, "Not after a toggle either: until the game restarts");

    // Audit 2.26b: deferred attribution across the next frame without a second
    // xrEndFrame on the same begun frame.
    CropFillRenderer deferred;
    Start(deferred);
    deferred.Configure(State());
    Shown(deferred, time += 11);
    deferred.DeferCheckAfterFailure(XR_ERROR_POSE_INVALID);
    const GameFrame d1(time += 11);
    Expect(deferred.Layer(d1.info, true, 0) == nullptr, "2.26b: fill held out after failure");
    deferred.SubmittedWithout(XR_ERROR_POSE_INVALID);
    const GameFrame d2(time += 11);
    Expect(deferred.Layer(d2.info, true, 0) == nullptr, "2.26b: stays held out when game frame also fails");
    deferred.SubmittedWithout(XR_SUCCESS);
    const GameFrame d3(time += 11);
    Expect(deferred.Layer(d3.info, true, 0) != nullptr, "2.26b: returns once a frame without fill succeeds");
    deferred.DeferCheckAfterFailure(XR_ERROR_LAYER_INVALID);
    deferred.SubmittedWithout(XR_SUCCESS);
    const GameFrame d4(time += 11);
    Expect(deferred.Layer(d4.info, true, 0) == nullptr &&
               deferred.Status().message.find("accepted without it") != std::string::npos,
           "2.26b: permanently disabled when next frame succeeds without fill");
}

// A slider dragged in the app saves new settings many times a second; each
// picture is a large copy on the thread that ends frames. Pictures are asked
// for a few times a second at most, and the last settings are the ones shown.
void TestRendererPacesItsRedraws() {
    CropFillRenderer renderer;
    Start(renderer);
    renderer.SetRedrawInterval(std::chrono::milliseconds(250));
    XrTime time = 1000;
    CropFillState state = State(CropFillStyle::kColor);
    renderer.Configure(state);
    Shown(renderer, time);
    Expect(g_uploads.count == 1, "The first picture is drawn at once");
    const auto start = std::chrono::steady_clock::now();
    int changes = 0;
    while (std::chrono::steady_clock::now() - start < std::chrono::milliseconds(700)) {
        state.settings.opacity = 20.0 + (changes % 60);
        ++changes;
        renderer.Configure(state);
        for (int i = 0; i < 3; ++i) {
            const GameFrame frame(time += 11);
            Expect(renderer.Layer(frame.info, true, 0) != nullptr, "The picture up stays shown while others are drawn");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    const int during = g_uploads.count - 1;
    Expect(changes > 40 && during >= 1 && during <= 4,
           std::to_string(changes) + " changes in 0.7 s make a few uploads, not one each: " + std::to_string(during));
    // The last settings are drawn once the drag ends.
    state.settings.opacity = 100.0;
    state.settings.tint = 0x00FF00;
    renderer.Configure(state);
    const int before = g_uploads.count;
    ShownUntil(
        renderer, time,
        [&] { return g_uploads.count > before && !g_uploads.pixels.empty() && (g_uploads.pixels[0] & 0x00FFFFFF) == 0x0000FF00; },
        "The last settings' picture");
    Expect(g_uploads.count - before <= 2, "...with one more drawing or two");
}

int Cpu() {
    TestNames();
    TestRectsFollowTheCropInTangentSpace();
    TestStylesAreDrawnAgainstTheCropEdges();
    TestControls();
    TestCornerRounding();
    TestHeadDirectionsAndTheCombinedField();
    TestImageCoordinates();
    TestPngLoadScaleAndAlpha();
    TestRaster();
    TestRendererSubmitsAProjectionOverTheGames();
    TestRendererFollowsSettingsAndTheHeadset();
    TestRendererLeavesFramesItDoesNotBelongIn();
    TestRendererWaitsWithoutBlocking();
    TestRendererPictureFromAPng();
    TestRendererSurvivesADrawingThatThrows();
    TestRendererStopsForARuntimeThatRefusesIt();
    TestRendererPacesItsRedraws();
    std::cout << "Performance Crop fill: " << g_checks << " CPU checks passed\n";
    return 0;
}

// The real Direct3D 11 upload path on WARP: the picture in the swapchain
// image is the picture drawn, texel for texel, in both channel orders.
int D3D11() {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    Expect(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device,
                                       nullptr, &context)),
           "A WARP device is made");
    constexpr int eye = 256; // 512 wide
    CropFillRenderer renderer;
    g_runtime = {};
    g_runtime.device = device.Get();
    renderer.SetEyeSize(eye, eye);
    XrGraphicsBindingD3D11KHR binding{XR_TYPE_GRAPHICS_BINDING_D3D11_KHR};
    binding.device = device.Get();
    renderer.Initialize(kSession, &binding, 16, Api(), LocateViews, nullptr);
    Expect(renderer.Status().available, "Direct3D 11 has an upload path");
    XrTime time = 1000;
    CropFillState state = State(CropFillStyle::kVisor);
    renderer.Configure(state);
    Shown(renderer, time);
    Expect(g_runtime.created.format == kRgbaSrgb && g_runtime.created.width == 2 * eye, "The swapchain is the fill's");

    CropFillGeometry geometry;
    for (std::uint32_t i = 0; i < 2; ++i) {
        geometry.eyes[i].native = {g_runtime.fovs[i].angleLeft, g_runtime.fovs[i].angleRight, g_runtime.fovs[i].angleUp,
                                   g_runtime.fovs[i].angleDown};
        geometry.eyes[i].crop = CropFractionsForEye(state.crop, i);
        geometry.eyes[i].orientation_y = g_runtime.poses[i].orientation.y;
        geometry.eyes[i].orientation_w = g_runtime.poses[i].orientation.w;
    }
    const auto read = [&](std::size_t index) {
        D3D11_TEXTURE2D_DESC desc{};
        g_runtime.textures[index]->GetDesc(&desc);
        desc.Usage = D3D11_USAGE_STAGING;
        desc.BindFlags = 0;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11Texture2D> staging;
        Expect(SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &staging)), "A staging texture is made");
        context->CopyResource(staging.Get(), g_runtime.textures[index].Get());
        D3D11_MAPPED_SUBRESOURCE mapped{};
        Expect(SUCCEEDED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped)), "The image is read back");
        std::vector<std::uint32_t> pixels(static_cast<std::size_t>(desc.Width) * desc.Height);
        for (UINT row = 0; row < desc.Height; ++row) {
            std::memcpy(&pixels[static_cast<std::size_t>(row) * desc.Width],
                        static_cast<const std::uint8_t*>(mapped.pData) + static_cast<std::size_t>(row) * mapped.RowPitch,
                        static_cast<std::size_t>(desc.Width) * 4);
        }
        context->Unmap(staging.Get(), 0);
        return pixels;
    };
    Expect(read(0) == RasterizeCropFill(state.settings, geometry, nullptr, eye, eye, true).pixels,
           "Direct3D 11: the swapchain image holds the picture, texel for texel");
    Expect(read(1)[0] == 0xffff00ffu, "Direct3D 11: the images not acquired are untouched");
    // A change goes to the next image the runtime hands out.
    state.settings.style = CropFillStyle::kHalo;
    renderer.Configure(state);
    const auto predicate = test_d3d11::BindOcclusionPredicate(device.Get(), context.Get(), FALSE);
    ShownUntil(renderer, time, [&] { return renderer.Status().uploads == 2; }, "The second picture");
    Expect(test_d3d11::CheckAndClearPredicate(context.Get(), predicate.Get(), FALSE),
           "The fill upload restores the game's predicate");
    Expect(read(1) == RasterizeCropFill(state.settings, geometry, nullptr, eye, eye, true).pixels,
           "Direct3D 11: a changed picture is copied to the image acquired for it");
    renderer.Shutdown();

    // A game whose device guards its immediate context (multithread
    // protection): every copy of a picture is made with the device's lock
    // held, whenever the drawing thread happens to finish.
    {
        ComPtr<ID3D11Multithread> guard;
        Expect(SUCCEEDED(context.As(&guard)), "The context has ID3D11Multithread");
        guard->SetMultithreadProtected(TRUE);
        CropFillRenderer guarded;
        g_runtime = {};
        g_runtime.device = device.Get();
        guarded.SetEyeSize(64, 64);
        guarded.SetRedrawInterval(std::chrono::milliseconds(0));
        guarded.Initialize(kSession, &binding, 16, Api(), LocateViews, nullptr);
        g_runtime.device_lock = guard.Get();
        CropFillState changing = State(CropFillStyle::kColor);
        guarded.Configure(changing);
        Shown(guarded, time);
        for (int change = 0; change < 12; ++change) {
            changing.settings.opacity = 30.0 + change;
            guarded.Configure(changing);
            const std::uint64_t uploads = guarded.Status().uploads;
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            // Frames as fast as they come: the picture is finished at any point of one.
            while (guarded.Status().uploads == uploads) {
                const GameFrame frame(time += 11);
                guarded.Layer(frame.info, true, 0);
                Expect(std::chrono::steady_clock::now() < deadline, "A changed picture never went up");
            }
        }
        Expect(g_runtime.acquired_locked == 13 && g_runtime.acquired_unlocked == 0,
               "Direct3D 11: every picture is copied with the game's device lock held (" +
                   std::to_string(g_runtime.acquired_locked) + " held, " + std::to_string(g_runtime.acquired_unlocked) +
                   " not)");
        g_runtime.device_lock = nullptr;
        guarded.Shutdown();
        // The checking threads have all had the lock by now.
        guard->Enter();
        guard->Leave();
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    std::cout << "Performance Crop fill: " << g_checks << " Direct3D 11 (WARP) checks passed\n";
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    try {
        if (argc > 1 && std::string(argv[1]) == "d3d11") {
            return D3D11();
        }
        return Cpu();
    } catch (const std::exception& error) {
        std::cerr << "FAILED: " << error.what() << '\n';
        return 1;
    }
}
