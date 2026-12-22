#include "depthxr/crop_fill.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace depthxr {
namespace {

constexpr double kPi = 3.14159265358979323846;
// A field of view, a cut or an orientation that differs by less is the same
// picture (a runtime's floats, an eye-tracked IPD's last digits).
constexpr double kGeometryTolerance = 1e-4;
// The longest fade from the game's edge (softness 100), in tangent units:
// about 19 degrees at the middle of the image.
constexpr double kMaxFadeDistance = 0.35;

bool Near(double lhs, double rhs, double tolerance = kGeometryTolerance) {
    return std::abs(lhs - rhs) <= tolerance;
}

// 0 below `from`, 1 above `to`, smooth between (a step when they meet).
double Smooth(double from, double to, double value) {
    if (to <= from) {
        return value > from ? 1.0 : 0.0;
    }
    const double t = std::clamp((value - from) / (to - from), 0.0, 1.0);
    return t * t * (3.0 - 2.0 * t);
}

// 1 between `from` and `to`, falling to 0 over `edge` either side.
double Band(double from, double to, double edge, double value) {
    return Smooth(from - edge, from, value) * (1.0 - Smooth(to, to + edge, value));
}

double Percent(double value, double maximum) {
    if (!std::isfinite(value)) {
        return 0.0;
    }
    return std::clamp(value, 0.0, maximum) / 100.0;
}

// The smallest box of directions from the head that holds each eye's
// rectangle (`rect_of` picks which: the whole image, or the kept part;
// `direction_of` how a point's direction is measured).
template <typename RectOf, typename DirectionOf>
CropFillField FieldOf(const CropFillGeometry& geometry, RectOf rect_of, DirectionOf direction_of) {
    CropFillField field;
    bool first = true;
    const auto include = [&](const CropFillEye& eye, double x, double y) {
        const CropFillDirection direction = direction_of(eye, x, y);
        if (first) {
            field = {direction.azimuth, direction.azimuth, direction.elevation, direction.elevation};
            first = false;
            return;
        }
        field.azimuth_min = std::min(field.azimuth_min, direction.azimuth);
        field.azimuth_max = std::max(field.azimuth_max, direction.azimuth);
        field.elevation_min = std::min(field.elevation_min, direction.elevation);
        field.elevation_max = std::max(field.elevation_max, direction.elevation);
    };
    // The extremes lie on the images' edges (their middles as often as their
    // corners, in elevation).
    constexpr int kSteps = 16;
    for (const CropFillEye& eye : geometry.eyes) {
        const CropFillRect rect = rect_of(eye);
        for (int i = 0; i <= kSteps; ++i) {
            const double t = static_cast<double>(i) / kSteps;
            const double x = rect.left + (rect.right - rect.left) * t;
            const double y = rect.down + (rect.up - rect.down) * t;
            include(eye, x, rect.down);
            include(eye, x, rect.up);
            include(eye, rect.left, y);
            include(eye, rect.right, y);
        }
        // Where an edge crosses the eye's own axes: an uncanted eye's exact extremes.
        const double x = std::clamp(0.0, rect.left, rect.right), y = std::clamp(0.0, rect.down, rect.up);
        include(eye, x, rect.down);
        include(eye, x, rect.up);
        include(eye, rect.left, y);
        include(eye, rect.right, y);
    }
    return field;
}

// std::hypot without its care for overflow, which costs most of a rounded
// picture's drawing time and which directions and tangents never need.
double Length(double x, double y) { return std::sqrt(x * x + y * y); }

// How far outside an ellipse about the origin (radii a, b > 0) a point of the
// first quadrant lies; under 0 inside. The nearest point is found by a few
// steps along the ellipse's evolute, which settle for any proportions.
// Outside, (away_x, away_y) is the unit direction from that point.
double EllipseDistance(double a, double b, double px, double py, double& away_x, double& away_y) {
    const double level = Length(px / a, py / b);
    if (level <= 1.0) {
        return (level - 1.0) * std::min(a, b);
    }
    double tx = 0.7071067811865476, ty = 0.7071067811865476;
    for (int i = 0; i < 4; ++i) {
        const double x = a * tx, y = b * ty;
        const double ex = (a * a - b * b) * tx * tx * tx / a;
        const double ey = (b * b - a * a) * ty * ty * ty / b;
        const double rx = x - ex, ry = y - ey;
        const double qx = px - ex, qy = py - ey;
        const double r = Length(rx, ry), q = Length(qx, qy);
        if (!(q > 0.0)) {
            break;
        }
        tx = std::clamp((qx * r / q + ex) / a, 0.0, 1.0);
        ty = std::clamp((qy * r / q + ey) / b, 0.0, 1.0);
        const double t = Length(tx, ty);
        if (!(t > 0.0)) {
            break;
        }
        tx /= t;
        ty /= t;
    }
    const double distance = Length(px - a * tx, py - b * ty);
    if (distance > 0.0) {
        away_x = (px - a * tx) / distance;
        away_y = (py - b * ty) / distance;
    }
    return distance;
}

// CropFillOpeningDistance, and outside the shape the unit direction (in
// azimuth and elevation) the distance grows fastest in.
double OpeningDistance(const CropFillField& opening, double rounding, const CropFillDirection& direction, double& away_x,
                       double& away_y) {
    const double half_width = 0.5 * (opening.azimuth_max - opening.azimuth_min);
    const double half_height = 0.5 * (opening.elevation_max - opening.elevation_min);
    const double from_x = direction.azimuth - 0.5 * (opening.azimuth_min + opening.azimuth_max);
    const double from_y = direction.elevation - 0.5 * (opening.elevation_min + opening.elevation_max);
    const double px = std::abs(from_x), py = std::abs(from_y);
    rounding = std::isfinite(rounding) ? std::clamp(rounding, 0.0, 1.0) : 0.0;
    const double radius_x = rounding * half_width, radius_y = rounding * half_height;
    double distance = 0.0, nx = 0.0, ny = 0.0;
    // Past where a corner's curve starts, on both axes: the corner's ellipse.
    const double corner_x = px - (half_width - radius_x), corner_y = py - (half_height - radius_y);
    const double out_x = px - half_width, out_y = py - half_height;
    if (corner_x > 0.0 && corner_y > 0.0 && radius_x > 0.0 && radius_y > 0.0) {
        distance = EllipseDistance(radius_x, radius_y, corner_x, corner_y, nx, ny);
    } else if (out_x > 0.0 && out_y > 0.0) {
        distance = Length(out_x, out_y);
        nx = out_x / distance;
        ny = out_y / distance;
    } else {
        distance = std::max(out_x, out_y);
        (out_x > out_y ? nx : ny) = 1.0;
    }
    away_x = from_x < 0.0 ? -nx : nx;
    away_y = from_y < 0.0 ? -ny : ny;
    return distance;
}

// Everything a picture's points share: worked out once for a raster.
struct Shader {
    const CropFillSettings& settings;
    const CropFillImage* image;
    CropFillEye eyes[2];
    CropFillRect kept[2];
    CropFillField field;
    // The rounded opening's box of directions and how round it is (0-1);
    // 0 leaves the opening each eye's kept rectangle.
    CropFillField opening;
    double rounding{0.0};
    double fade{0.0};
    double gain{0.0}; // opacity x brightness
    double tint[3]{1.0, 1.0, 1.0};
    bool needs_direction{false};

    Shader(const CropFillSettings& settings_in, const CropFillGeometry& geometry, const CropFillField& field_in,
           const CropFillImage* image_in)
        : settings(settings_in), image(image_in && image_in->Valid() ? image_in : nullptr), field(field_in) {
        for (int i = 0; i < 2; ++i) {
            eyes[i] = geometry.eyes[i];
            kept[i] = CropFillKeptRect(eyes[i]);
        }
        rounding = Percent(settings.rounding, 100.0);
        if (rounding > 0.0) {
            opening = CropFillKeptField(geometry);
        }
        fade = CropFillFadeDistance(settings);
        gain = Percent(settings.opacity, 100.0) * Percent(settings.brightness, 200.0);
        tint[0] = ((settings.tint >> 16) & 0xFF) / 255.0;
        tint[1] = ((settings.tint >> 8) & 0xFF) / 255.0;
        tint[2] = (settings.tint & 0xFF) / 255.0;
        needs_direction = settings.style == CropFillStyle::kVisor || settings.style == CropFillStyle::kHalo ||
                          settings.style == CropFillStyle::kImage;
    }

    // The PNG over black at a direction, before the tint.
    CropFillColor Sample(const CropFillDirection& direction) const {
        double u = 0.0, v = 0.0;
        if (!image ||
            !CropFillImageCoordinates(field, settings.image_fit, image->width, image->height, direction, u, v)) {
            return {};
        }
        // Texel centres at (i + 0.5) / size; the edge texels repeat outward.
        const double fx = std::clamp(u * image->width - 0.5, 0.0, static_cast<double>(image->width - 1));
        const double fy = std::clamp(v * image->height - 0.5, 0.0, static_cast<double>(image->height - 1));
        const int x0 = static_cast<int>(fx), y0 = static_cast<int>(fy);
        const int x1 = std::min(x0 + 1, image->width - 1), y1 = std::min(y0 + 1, image->height - 1);
        const double wx = fx - x0, wy = fy - y0;
        CropFillColor color;
        const auto add = [&](int x, int y, double weight) {
            const std::uint8_t* texel = image->rgba.data() + (static_cast<std::size_t>(y) * image->width + x) * 4;
            const double alpha = weight * texel[3] / (255.0 * 255.0);
            color.red += alpha * texel[0];
            color.green += alpha * texel[1];
            color.blue += alpha * texel[2];
        };
        add(x0, y0, (1.0 - wx) * (1.0 - wy));
        add(x1, y0, wx * (1.0 - wy));
        add(x0, y1, (1.0 - wx) * wy);
        add(x1, y1, wx * wy);
        return color;
    }

    // How far outside the rounded opening a point of an eye's tangent space
    // lies, in tangent units; 0 inside it, and always 0 without rounding.
    // The opening is one shape by direction from the head, so both eyes see
    // the same curve. Its distance is measured in directions (radians) and
    // brought to the eye's tangent units by how fast it grows there.
    double Rounded(std::uint32_t eye_index, double x, double y) const {
        if (rounding <= 0.0) {
            return 0.0;
        }
        const CropFillEye& eye = eyes[eye_index & 1];
        const CropFillDirection direction = CropFillOpeningDirection(eye, x, y);
        double away_x = 0.0, away_y = 0.0;
        const double here = OpeningDistance(opening, rounding, direction, away_x, away_y);
        if (here <= 0.0) {
            return 0.0;
        }
        // How much the distance grows per tangent unit, along x and along y:
        // the direction it grows in, through how the direction turns there.
        constexpr double kStep = 1e-3;
        const CropFillDirection right = CropFillOpeningDirection(eye, x + kStep, y);
        const CropFillDirection up = CropFillOpeningDirection(eye, x, y + kStep);
        const double along_x =
            (away_x * (right.azimuth - direction.azimuth) + away_y * (right.elevation - direction.elevation)) / kStep;
        const double along_y =
            (away_x * (up.azimuth - direction.azimuth) + away_y * (up.elevation - direction.elevation)) / kStep;
        const double slope = Length(along_x, along_y);
        return std::isfinite(slope) && slope > 1e-3 ? here / slope : here;
    }

    CropFillColor Shade(std::uint32_t eye_index, double x, double y) const {
        return Shade(eye_index, x, y, Rounded(eye_index, x, y));
    }

    // `rounded` is Rounded() at the point.
    CropFillColor Shade(std::uint32_t eye_index, double x, double y, double rounded) const {
        const CropFillRect& rect = kept[eye_index & 1];
        const double dx = std::max({rect.left - x, x - rect.right, 0.0});
        const double dy = std::max({rect.down - y, y - rect.up, 0.0});
        // The opening is what both the rectangle and the rounded shape
        // leave: a point is as far outside it as the farther of the two.
        const double distance = rounded > 0.0 ? std::max(std::hypot(dx, dy), rounded) : std::hypot(dx, dy);
        if (distance <= 0.0 || gain <= 0.0) {
            return {}; // under the game's image
        }
        CropFillDirection direction;
        if (needs_direction) {
            direction = CropFillHeadDirection(eyes[eye_index & 1], x, y);
        }
        CropFillColor color;
        double grey = 1.0;
        // The shapes start where the fade ends, so a soft edge fades the
        // shape nearest the opening in from black instead of hiding it.
        const double shape = std::max(distance - fade, 0.0);
        switch (settings.style) {
        case CropFillStyle::kHelmet: {
            // A lit lip at the opening, padding behind it, a seam, then the
            // shell darkening outward.
            const double shell = 0.16 + 0.26 * (1.0 - Smooth(0.05, 0.45, shape));
            const double lip = 1.0 - Smooth(0.008, 0.03, shape);
            grey = shell + lip * (0.85 - shell);
            grey *= 1.0 - 0.35 * Band(0.137, 0.143, 0.004, shape);
            break;
        }
        case CropFillStyle::kVisor: {
            // A dark frame with one bright line around the opening, ribs
            // below it and heavier corners.
            grey = 0.10 + 0.12 * (1.0 - Smooth(0.0, 0.5, shape));
            if (dx > 0.0 && dy > 0.0) {
                grey += 0.05;
            }
            if (y < rect.down) {
                const double phase = direction.elevation / (3.5 * kPi / 180.0);
                if (phase - std::floor(phase) < 0.35) {
                    grey += 0.07;
                }
            }
            const double line = Band(0.035, 0.05, 0.004, shape);
            grey += line * (0.9 - grey);
            break;
        }
        case CropFillStyle::kHalo: {
            // A dark cockpit, and the halo's bar arching over the opening:
            // lowest straight ahead, a tube lit along its middle.
            grey = 0.07 + 0.05 * (1.0 - Smooth(0.0, 0.4, shape));
            const double above = y - rect.up - fade;
            if (above > 0.0) {
                const double lower = 0.015 + 0.10 * direction.azimuth * direction.azimuth;
                constexpr double thickness = 0.11;
                const double across = (above - lower) / thickness;
                if (across > 0.0 && across < 1.0) {
                    const double centred = 2.0 * across - 1.0;
                    grey = 0.2 + 0.6 * (1.0 - centred * centred);
                }
            }
            break;
        }
        case CropFillStyle::kColor:
            grey = 1.0;
            break;
        case CropFillStyle::kImage:
            color = Sample(direction);
            break;
        }
        if (settings.style != CropFillStyle::kImage) {
            color = {grey, grey, grey};
        }
        const double shown = gain * Smooth(0.0, fade, distance);
        color.red = std::clamp(color.red * tint[0] * shown, 0.0, 1.0);
        color.green = std::clamp(color.green * tint[1] * shown, 0.0, 1.0);
        color.blue = std::clamp(color.blue * tint[2] * shown, 0.0, 1.0);
        return color;
    }
};

} // namespace

std::string_view CropFillStyleName(CropFillStyle style) {
    switch (style) {
    case CropFillStyle::kHelmet:
        return "helmet";
    case CropFillStyle::kVisor:
        return "visor";
    case CropFillStyle::kHalo:
        return "halo";
    case CropFillStyle::kColor:
        return "color";
    case CropFillStyle::kImage:
        return "image";
    }
    return "helmet";
}

std::string_view CropFillFitName(CropFillFit fit) {
    switch (fit) {
    case CropFillFit::kStretch:
        return "stretch";
    case CropFillFit::kCover:
        return "cover";
    case CropFillFit::kContain:
        return "contain";
    }
    return "stretch";
}

bool SameCropFillSettings(const CropFillSettings& lhs, const CropFillSettings& rhs) {
    return lhs.enabled == rhs.enabled && lhs.style == rhs.style && lhs.tint == rhs.tint &&
           Near(lhs.opacity, rhs.opacity, 1e-9) && Near(lhs.brightness, rhs.brightness, 1e-9) &&
           Near(lhs.softness, rhs.softness, 1e-9) && Near(lhs.rounding, rhs.rounding, 1e-9) &&
           lhs.image_path == rhs.image_path &&
           lhs.image_fit == rhs.image_fit;
}

bool SameCropFillGeometry(const CropFillGeometry& lhs, const CropFillGeometry& rhs) {
    for (int i = 0; i < 2; ++i) {
        const CropFillEye& a = lhs.eyes[i];
        const CropFillEye& b = rhs.eyes[i];
        if (!Near(a.native.angle_left, b.native.angle_left) || !Near(a.native.angle_right, b.native.angle_right) ||
            !Near(a.native.angle_up, b.native.angle_up) || !Near(a.native.angle_down, b.native.angle_down) ||
            !Near(a.crop.left, b.crop.left) || !Near(a.crop.right, b.crop.right) || !Near(a.crop.top, b.crop.top) ||
            !Near(a.crop.bottom, b.crop.bottom) || !Near(a.convergence_shift, b.convergence_shift)) {
            return false;
        }
        // q and -q are one orientation.
        const double dot = a.orientation_x * b.orientation_x + a.orientation_y * b.orientation_y +
                           a.orientation_z * b.orientation_z + a.orientation_w * b.orientation_w;
        if (!Near(std::abs(dot), 1.0)) {
            return false;
        }
    }
    return true;
}

ViewFov CropFillOuterFov(const CropFillEye& eye) {
    ViewFov outer = eye.native;
    const CropFillRect kept = CropFillKeptRect(eye);
    outer.angle_left = std::min(outer.angle_left, std::atan(kept.left));
    outer.angle_right = std::max(outer.angle_right, std::atan(kept.right));
    outer.angle_up = std::max(outer.angle_up, std::atan(kept.up));
    outer.angle_down = std::min(outer.angle_down, std::atan(kept.down));
    return outer;
}

CropFillRect CropFillNativeRect(const CropFillEye& eye) {
    const ViewFov outer = CropFillOuterFov(eye);
    return {std::tan(outer.angle_left), std::tan(outer.angle_right), std::tan(outer.angle_down),
            std::tan(outer.angle_up)};
}

CropFillRect CropFillKeptRect(const CropFillEye& eye) {
    ViewFov source = eye.native;
    if (std::isfinite(eye.convergence_shift) && std::abs(eye.convergence_shift) >= 0.0001) {
        source.angle_left = std::atan(std::tan(source.angle_left) + eye.convergence_shift);
        source.angle_right = std::atan(std::tan(source.angle_right) + eye.convergence_shift);
    }
    const ViewFov kept = CropViewFov(source, eye.crop);
    return {std::tan(kept.angle_left), std::tan(kept.angle_right), std::tan(kept.angle_down),
            std::tan(kept.angle_up)};
}

double CropFillDistance(const CropFillRect& kept, double x, double y) {
    const double dx = std::max({kept.left - x, x - kept.right, 0.0});
    const double dy = std::max({kept.down - y, y - kept.up, 0.0});
    return std::hypot(dx, dy);
}

namespace {

// An eye's tangent-space point as a ray from the head: the eye looks down
// its -z, so the point's ray is (x, y, -1), turned by the eye's orientation
// (v + 2w(u x v) + 2u x (u x v) for a unit q = (u, w)).
struct HeadRay {
    double x{0.0}, y{0.0}, z{-1.0};
};

HeadRay RayFromHead(const CropFillEye& eye, double x, double y) {
    double qx = eye.orientation_x, qy = eye.orientation_y, qz = eye.orientation_z, qw = eye.orientation_w;
    const double length = std::sqrt(qx * qx + qy * qy + qz * qz + qw * qw);
    if (!std::isfinite(length) || length < 1e-9) {
        qx = qy = qz = 0.0;
        qw = 1.0;
    } else {
        qx /= length;
        qy /= length;
        qz /= length;
        qw /= length;
    }
    const double vx = x, vy = y, vz = -1.0;
    const double tx = 2.0 * (qy * vz - qz * vy), ty = 2.0 * (qz * vx - qx * vz), tz = 2.0 * (qx * vy - qy * vx);
    return {vx + qw * tx + (qy * tz - qz * ty), vy + qw * ty + (qz * tx - qx * tz), vz + qw * tz + (qx * ty - qy * tx)};
}

} // namespace

CropFillDirection CropFillHeadDirection(const CropFillEye& eye, double x, double y) {
    const HeadRay ray = RayFromHead(eye, x, y);
    return {std::atan2(ray.x, -ray.z), std::atan2(ray.y, std::hypot(ray.x, ray.z))};
}

CropFillDirection CropFillOpeningDirection(const CropFillEye& eye, double x, double y) {
    const HeadRay ray = RayFromHead(eye, x, y);
    // Forward of the head only: a ray a canted eye sees past the side counts
    // as at the side.
    const double forward = std::max(-ray.z, 1e-6);
    return {std::atan2(ray.x, forward), std::atan2(ray.y, forward)};
}

CropFillField CropFillCombinedField(const CropFillGeometry& geometry) {
    return FieldOf(geometry, [](const CropFillEye& eye) { return CropFillNativeRect(eye); }, CropFillHeadDirection);
}

CropFillField CropFillKeptField(const CropFillGeometry& geometry) {
    return FieldOf(geometry, [](const CropFillEye& eye) { return CropFillKeptRect(eye); }, CropFillOpeningDirection);
}

double CropFillOpeningDistance(const CropFillField& opening, double rounding, const CropFillDirection& direction) {
    double away_x = 0.0, away_y = 0.0;
    return OpeningDistance(opening, rounding, direction, away_x, away_y);
}

CropFillImage ShrinkCropFillImage(CropFillImage image, int max_side) {
    max_side = std::max(max_side, 1);
    while (image.Valid() && (image.width > max_side || image.height > max_side)) {
        CropFillImage half;
        half.width = std::max(image.width / 2, 1);
        half.height = std::max(image.height / 2, 1);
        half.rgba.resize(static_cast<std::size_t>(half.width) * half.height * 4);
        for (int y = 0; y < half.height; ++y) {
            for (int x = 0; x < half.width; ++x) {
                // Colours weigh by their alpha, so a transparent texel's
                // colour does not bleed into its neighbours.
                unsigned alpha = 0, red = 0, green = 0, blue = 0;
                for (int sy = 0; sy < 2; ++sy) {
                    for (int sx = 0; sx < 2; ++sx) {
                        const int px = std::min(2 * x + sx, image.width - 1);
                        const int py = std::min(2 * y + sy, image.height - 1);
                        const std::uint8_t* texel =
                            image.rgba.data() + (static_cast<std::size_t>(py) * image.width + px) * 4;
                        alpha += texel[3];
                        red += texel[0] * texel[3];
                        green += texel[1] * texel[3];
                        blue += texel[2] * texel[3];
                    }
                }
                std::uint8_t* out = half.rgba.data() + (static_cast<std::size_t>(y) * half.width + x) * 4;
                out[0] = alpha ? static_cast<std::uint8_t>((red + alpha / 2) / alpha) : 0;
                out[1] = alpha ? static_cast<std::uint8_t>((green + alpha / 2) / alpha) : 0;
                out[2] = alpha ? static_cast<std::uint8_t>((blue + alpha / 2) / alpha) : 0;
                out[3] = static_cast<std::uint8_t>((alpha + 2) / 4);
            }
        }
        image = std::move(half);
    }
    return image;
}

bool CropFillImageCoordinates(const CropFillField& field, CropFillFit fit, int width, int height,
                              const CropFillDirection& direction, double& u, double& v) {
    const double azimuth_span = field.azimuth_max - field.azimuth_min;
    const double elevation_span = field.elevation_max - field.elevation_min;
    if (width <= 0 || height <= 0 || !(azimuth_span > 0.0) || !(elevation_span > 0.0)) {
        return false;
    }
    if (fit == CropFillFit::kStretch) {
        u = (direction.azimuth - field.azimuth_min) / azimuth_span;
        v = (field.elevation_max - direction.elevation) / elevation_span;
    } else {
        // Radians a texel spans, the same both ways: the larger covers the
        // field of view, the smaller keeps all of the picture inside it.
        const double per_x = azimuth_span / width, per_y = elevation_span / height;
        const double scale = fit == CropFillFit::kCover ? std::max(per_x, per_y) : std::min(per_x, per_y);
        u = 0.5 + (direction.azimuth - 0.5 * (field.azimuth_min + field.azimuth_max)) / (scale * width);
        v = 0.5 - (direction.elevation - 0.5 * (field.elevation_min + field.elevation_max)) / (scale * height);
    }
    // The field's own edge can land a rounding step outside.
    constexpr double kEdge = 1e-9;
    if (u < -kEdge || u > 1.0 + kEdge || v < -kEdge || v > 1.0 + kEdge) {
        return false;
    }
    u = std::clamp(u, 0.0, 1.0);
    v = std::clamp(v, 0.0, 1.0);
    return true;
}

double CropFillFadeDistance(const CropFillSettings& settings) {
    return Percent(settings.softness, 100.0) * kMaxFadeDistance;
}

CropFillColor ShadeCropFill(const CropFillSettings& settings, const CropFillGeometry& geometry,
                            const CropFillField& field, std::uint32_t eye_index, double x, double y,
                            const CropFillImage* image) {
    return Shader(settings, geometry, field, image).Shade(eye_index, x, y);
}

double CropFillCoverage(double texels) {
    return std::clamp(texels - 1.0, 0.0, 1.0);
}

namespace {

double SrgbToLinear(double value) {
    return value <= 0.04045 ? value / 12.92 : std::pow((value + 0.055) / 1.055, 2.4);
}

double LinearToSrgb(double value) {
    return value <= 0.0031308 ? value * 12.92 : 1.055 * std::pow(value, 1.0 / 2.4) - 0.055;
}

} // namespace

CropFillBitmap RasterizeCropFill(const CropFillSettings& settings, const CropFillGeometry& geometry,
                                 const CropFillImage* image, int eye_width, int eye_height, bool rgba) {
    CropFillBitmap bitmap;
    if (eye_width <= 0 || eye_height <= 0) {
        return bitmap;
    }
    bitmap.eye_width = eye_width;
    bitmap.eye_height = eye_height;
    // Transparent: the game's image shows through, and an eye whose field of
    // view cannot be drawn covers nothing.
    constexpr std::uint32_t kClear = 0x00000000u;
    constexpr std::uint32_t kOpaque = 0xFF000000u;
    bitmap.pixels.assign(static_cast<std::size_t>(eye_width) * 2 * eye_height, kClear);
    const Shader shader(settings, geometry, CropFillCombinedField(geometry), image);
    const auto byte = [](double value) { return static_cast<std::uint32_t>(std::lround(value * 255.0)); };
    for (std::uint32_t eye = 0; eye < 2; ++eye) {
        const CropFillRect native = CropFillNativeRect(geometry.eyes[eye]);
        const CropFillRect& kept = shader.kept[eye];
        const double step_x = (native.right - native.left) / eye_width;
        const double step_y = (native.up - native.down) / eye_height;
        if (!std::isfinite(step_x) || !std::isfinite(step_y) || step_x <= 0.0 || step_y <= 0.0) {
            continue; // a degenerate field of view stays transparent
        }
        for (int row = 0; row < eye_height; ++row) {
            // Row 0 is the image's top: the field of view's upper edge.
            const double y = native.up - (row + 0.5) * step_y;
            const double out_y = std::max({kept.down - y, y - kept.up, 0.0}) / step_y;
            std::uint32_t* out = bitmap.pixels.data() + static_cast<std::size_t>(row) * eye_width * 2 + eye * eye_width;
            for (int column = 0; column < eye_width; ++column) {
                const double x = native.left + (column + 0.5) * step_x;
                const double out_x = std::max({kept.left - x, x - kept.right, 0.0}) / step_x;
                // A rounded opening's edge in texels, by the longer of a
                // texel's sides: clear for a whole texel whichever way it runs.
                const double rounded = shader.Rounded(eye, x, y);
                const double outside = rounded > 0.0 ? std::max({out_x, out_y, rounded / std::max(step_x, step_y)})
                                                     : std::max(out_x, out_y);
                const double coverage = CropFillCoverage(outside);
                if (coverage <= 0.0) {
                    continue; // the opening, and the texels a sample of its edge reaches
                }
                CropFillColor color = shader.Shade(eye, x, y, rounded);
                std::uint32_t alpha = kOpaque;
                if (coverage < 1.0) {
                    // Premultiplied where the blend happens: in linear light.
                    color.red = LinearToSrgb(SrgbToLinear(color.red) * coverage);
                    color.green = LinearToSrgb(SrgbToLinear(color.green) * coverage);
                    color.blue = LinearToSrgb(SrgbToLinear(color.blue) * coverage);
                    alpha = byte(coverage) << 24;
                }
                const std::uint32_t red = byte(color.red), green = byte(color.green), blue = byte(color.blue);
                out[column] = rgba ? alpha | (blue << 16) | (green << 8) | red : alpha | (red << 16) | (green << 8) | blue;
            }
        }
    }
    return bitmap;
}

} // namespace depthxr
