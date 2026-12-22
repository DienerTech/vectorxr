#pragma once

#include <cstdint>
#include <string_view>
#include <vector>

#include "depthxr/effects.h"
#include "depthxr/performance_crop.h"
#include "depthxr/settings.h"

namespace depthxr {

// Performance Crop's fill: the picture shown in the area the crop cut away,
// instead of black. This file is the picture alone, drawn on the CPU from the
// settings and the eyes' fields of view (no graphics API, no OpenXR call);
// crop_fill_renderer.h submits it.
//
// Each eye's picture covers the runtime's own (uncropped) field of view,
// linear in tangent space as a projection layer's image is. It is composited
// OVER the game's cropped image, so it is transparent where that image is
// (the kept rectangle: an opening in the picture) and opaque in the margins
// the crop left. Shapes follow each eye's own kept rectangle (the
// crop's edges, in that eye's tangent space), so any headset and any crop
// fit. What is not an edge (a PNG, the halo's arc, the visor's ribs) is
// placed by direction from the head, the same in both eyes, so the eyes see
// one picture and not two.

std::string_view CropFillStyleName(CropFillStyle style);
std::string_view CropFillFitName(CropFillFit fit);
bool SameCropFillSettings(const CropFillSettings& lhs, const CropFillSettings& rhs);

// One eye: the runtime's field of view, the part of each edge the crop cut,
// and the eye's orientation relative to the head (the VIEW space), which is
// not the identity on a headset with canted displays.
struct CropFillEye {
    ViewFov native;
    CropFractions crop;
    double orientation_x{0.0}, orientation_y{0.0}, orientation_z{0.0}, orientation_w{1.0};
    // Per-eye horizontal tangent shift applied before cropping when Depth
    // convergence is active and Depth Lock (depthAnchor) is off.
    double convergence_shift{0.0};
};

struct CropFillGeometry {
    CropFillEye eyes[2];
};

// Whether a picture drawn for `lhs` fits `rhs` (fields of view, cuts and
// orientations equal within what a runtime's floats repeat).
bool SameCropFillGeometry(const CropFillGeometry& lhs, const CropFillGeometry& rhs);

// A rectangle in an eye's tangent space (x to the right, y up).
struct CropFillRect {
    double left{0.0}, right{0.0}, down{0.0}, up{0.0};
};

// The outer field of view the fill layer covers for `eye`: the union of the
// runtime's native field of view and the game's kept (possibly convergence-
// shifted) field of view, so the transparent opening never clips at the edge
// of the fill layer.
ViewFov CropFillOuterFov(const CropFillEye& eye);
CropFillRect CropFillNativeRect(const CropFillEye& eye);
// The part the game's cropped image covers.
CropFillRect CropFillKeptRect(const CropFillEye& eye);
// How far outside `kept` a point is, in tangent units; 0 inside and on it.
double CropFillDistance(const CropFillRect& kept, double x, double y);

// A direction from the head: azimuth to the right and elevation up, radians.
struct CropFillDirection {
    double azimuth{0.0}, elevation{0.0};
};

// Where the head sees an eye's tangent-space point.
CropFillDirection CropFillHeadDirection(const CropFillEye& eye, double x, double y);

// Both eyes' whole (uncropped) field of view, as directions from the head.
struct CropFillField {
    double azimuth_min{0.0}, azimuth_max{0.0}, elevation_min{0.0}, elevation_max{0.0};
};

CropFillField CropFillCombinedField(const CropFillGeometry& geometry);

// Corner rounding. The opening a rounded fill leaves is one shape for both
// eyes, by direction from the head: a rectangle with elliptical corners in
// the box of directions both eyes' kept rectangles span, which is that box at
// rounding 0 and the ellipse inside it at 1. Each eye sees the part of it
// inside its own kept rectangle, so the fill covers the corners of the game's
// image, and an edge the other eye sees past (the nose side, on most
// headsets and crops) stays where the crop put it.
//
// The shape's directions are an angle to the right and an angle up, each
// measured against straight ahead on its own (the angles of x/-z and y/-z of
// the ray from the head; `elevation` holds the second). An uncanted eye's
// straight edges are straight in them, so the kept rectangles' corners are
// the box's and any rounding rounds them; and they are angles, so the oval
// of a wide headset is round where it is looked at and not only at its ends.
CropFillDirection CropFillOpeningDirection(const CropFillEye& eye, double x, double y);
// The box of those directions both eyes' kept rectangles span.
CropFillField CropFillKeptField(const CropFillGeometry& geometry);
// How far outside the shape a direction lies, in radians; under 0 inside.
// `rounding` is 0-1.
double CropFillOpeningDistance(const CropFillField& opening, double rounding, const CropFillDirection& direction);

// A decoded picture: 8-bit RGBA rows from the top, alpha not premultiplied.
struct CropFillImage {
    int width{0}, height{0};
    std::vector<std::uint8_t> rgba;
    bool Valid() const {
        return width > 0 && height > 0 && rgba.size() == static_cast<std::size_t>(width) * height * 4;
    }
};

// Halves the picture (each texel the alpha-weighted mean of four) until
// neither side is longer than `max_side`.
CropFillImage ShrinkCropFillImage(CropFillImage image, int max_side);

// Where in a picture `width` x `height` a direction falls, 0-1 from its left
// and top; false outside the picture (CropFillFit::kContain's margins).
bool CropFillImageCoordinates(const CropFillField& field, CropFillFit fit, int width, int height,
                              const CropFillDirection& direction, double& u, double& v);

// The picture's colour at a point of an eye's tangent space, 0-1 per channel
// as the sRGB values written to the image (black inside the opening: the kept
// rectangle, less its corners with CropFillSettings::rounding).
// `image` is the PNG for CropFillStyle::kImage (none: black).
struct CropFillColor {
    double red{0.0}, green{0.0}, blue{0.0};
};

CropFillColor ShadeCropFill(const CropFillSettings& settings, const CropFillGeometry& geometry,
                            const CropFillField& field, std::uint32_t eye_index, double x, double y,
                            const CropFillImage* image);

// How far (tangent units) the picture takes to fade in from the game's edge.
double CropFillFadeDistance(const CropFillSettings& settings);

// How opaque the picture is at a point `texels` texels outside the kept
// rectangle (the larger of the two axes' distances, 0 inside): nothing up to
// one texel out, all of it from two. So the opening's edge, texture
// filtering included, lies wholly in the margin: no texel that a sample of
// the game's own image area can reach covers any of it.
double CropFillCoverage(double texels);

// Both eyes' pictures side by side (the left eye's in the left half), for an
// sRGB swapchain: 2 * eye_width by eye_height pixels, each 0xAABBGGRR in
// memory order R,G,B,A when `rgba`, else B,G,R,A. Alpha is the picture's
// coverage (0 over the game's image, 255 in the margins); the colours are
// premultiplied by it, in linear light, as an alpha-blended composition
// layer's are without XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT. (A
// texel is fully transparent, fully opaque, or one of the opening's edge
// whose colour the fade from black keeps near black: a compositor that took
// the colours for unpremultiplied would show the same picture.)
struct CropFillBitmap {
    int eye_width{0}, eye_height{0};
    std::vector<std::uint32_t> pixels;
};

CropFillBitmap RasterizeCropFill(const CropFillSettings& settings, const CropFillGeometry& geometry,
                                 const CropFillImage* image, int eye_width, int eye_height, bool rgba);

} // namespace depthxr
