#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "depthxr/effects.h"
#include "depthxr/settings.h"

namespace depthxr {

// Performance Crop (release/notes/fov-crop-evaluation.md): the field of view
// each eye of a primary stereo view configuration renders is narrowed in
// tangent (image) space in xrLocateViews, and the recommended image size of
// xrEnumerateViewConfigurationViews is scaled by the spans kept, so a game
// that follows the recommendation renders fewer pixels. Nothing is composed:
// the game renders straight into its smaller images and submits the cropped
// projection, which the runtime must accept (fovMutable).
//
// With VectorXR Quadviews, where the layer invents the four views from the
// runtime's two and composes them itself, the two it starts from are cropped
// the same way before the four are made: the peripheral views are the
// cropped eyes, at their smaller size, the focus views keep their own size
// and lie inside them, and the canvas the layer (or Frame Generation)
// composes each eye on is the cropped eye's.

// The part of each edge's tangent span cut away, 0..0.4.
struct CropFractions {
    double left{0.0};
    double right{0.0};
    double top{0.0};
    double bottom{0.0};
};

inline constexpr double kCropMaxEdgePercent = 40.0;

// Settings percentages for one eye of a stereo pair (0 = left eye): outer is
// the left eye's left edge and the right eye's right edge, inner the nose side.
CropFractions CropFractionsForEye(const CropSettings& settings, std::uint32_t eye_index);
bool CropIsNeutral(const CropSettings& settings);
// The part of the image width / height kept, and their product (the
// estimated pixel share of a game that follows the recommendation).
double CropRetainedWidth(const CropSettings& settings);
double CropRetainedHeight(const CropSettings& settings);
double CropRetainedPixels(const CropSettings& settings);

// Narrows `fov` in tangent space: each boundary moves inward by its fraction
// of the span between the boundaries, so asymmetric and canted projections
// keep their shape and a percentage means the same share of the image.
ViewFov CropViewFov(const ViewFov& fov, const CropFractions& fractions);

// A cut dimension is a multiple of this many texels.
inline constexpr std::uint32_t kCropSizeMultiple = 4;

// A recommended image dimension scaled by the part kept: a dimension that is
// cut is rounded down to a multiple of kCropSizeMultiple (at least one), one
// that is not stays the runtime's; never above the recommendation or
// `max_dimension` (when nonzero).
std::uint32_t CropRecommendedDimension(std::uint32_t recommended, double retained, std::uint32_t max_dimension);

// A focus view's field of view inside a cropped eye. Its size is the share
// (`*_percent`, 1-100) of the eye's uncropped tangent span it has without
// the crop, so cropping the edges does not shrink what is rendered sharply;
// it is centred on (`horizontal_center`, `vertical_center`), angles in the
// eye's tangent space (the configured offset plus the gaze), and moved,
// whole, to lie inside `cropped`. On an axis where it is as large as the
// cropped span or larger it is that span.
ViewFov CropQuadFocusFov(const ViewFov& native, const ViewFov& cropped, double horizontal_center,
                         double vertical_center, double horizontal_percent, double vertical_percent);

// The share of an eye's uncropped image dimension a focus view covers: its
// own (`percent`, 1-100), or the part the crop kept where that is smaller.
// Its recommended size is the uncropped recommendation scaled by this (and
// the focus density), so a focus view the crop does not reach keeps its size.
double CropQuadFocusShare(double percent, double retained);

// Whether the layer may crop, decided once per instance when the game first
// asks for its view sizes (primary stereo, or the quad views the layer
// invents from them).
enum class CropGate {
    kApply,
    kOff,           // not configured for this application, the suite is off, or nothing to crop
    kQuadviews,     // VectorXR Quadviews is on for the application, with views the layer does not invent
    kLayerConflict, // another API layer that changes the FOV is loaded
    kImmutable,     // the runtime does not allow a changed FOV (or would not say)
};

struct CropGateInput {
    bool configured{false}; // suite on, crop resolved on for the application, settings not neutral
    // Quadviews on for the application with quad views the crop leaves
    // alone: the runtime's own, or none the layer composes (it does that for
    // Direct3D 11 and Direct3D 12 games only).
    bool quadviews{false};
    bool conflicting_layer{false};
    // XrViewConfigurationProperties::fovMutable for primary stereo; empty
    // when the query failed.
    std::optional<bool> fov_mutable;
};

CropGate DecideCropGate(const CropGateInput& input);

// What the session's status says (the app's cropState).
enum class CropState {
    kOff,
    kRestart, // turned on or changed after the game asked for its view sizes
    kQuadviews,
    kLayerConflict,
    kImmutable,
    kNotStereo, // the game uses a view configuration the crop leaves alone
    kNoQuery,   // the game made no primary stereo view size query: nothing cropped
    kPending,   // cropped; the game has not created an eye-sized color swapchain yet
    kActive,    // cropped, and the game's swapchains follow the smaller recommendation
    kFullSize,  // cropped, but the game kept full-size (or larger) swapchains
};

std::string_view CropStateName(CropState state);

// One color swapchain the game created, against the recommendation. A
// double-wide (both eyes side by side) image counts per eye; images under a
// quarter of the cropped recommendation's area are another layer's (HUD,
// overlay) and are ignored.
enum class CropSwapchainFit {
    kIgnored,
    kHonored,
    kFullSize,
};

struct CropSwapchainExtents {
    std::uint32_t native_width{0}, native_height{0};
    std::uint32_t cropped_width{0}, cropped_height{0};
};

CropSwapchainFit JudgeCropSwapchain(std::uint32_t width, std::uint32_t height, const CropSwapchainExtents& extents);

// The peripheral view the game submitted in a quad-view frame, against the
// recommendation (`extents`: a peripheral view's sizes without and with the
// crop): honored when each cut axis is nearer the cropped size.
CropSwapchainFit JudgeCropQuadPeripheral(std::uint32_t width, std::uint32_t height,
                                         const CropSwapchainExtents& extents);

// Another API layer known to change the FOV: mledour's OpenXR-Layer-crop-fov
// (XR_APILAYER_MLEDOUR_fov_crop). Matched on its manifest/DLL name.
bool IsFovCropLayerName(std::string_view layer_name);

// mbucchia's Quad-Views-Foveated (XR_APILAYER_MBUCCHIA_quad_views_foveated)
// beside Performance Crop. Up to 1.1.3 it works on Direct3D 11 applications
// only, from 2.0 on Direct3D 12 and Vulkan ones too: for any other it
// bypasses itself at xrCreateInstance and changes nothing
// (QuadViewsFoveatedWorksOn). Where it works:
// - above VectorXR it may give the game quad views of its own (it keeps the
//   game's XR_VARJO_quad_views request to itself, so VectorXR cannot tell)
//   and compose them into the stereo views VectorXR sees: the crop stays off;
// - below VectorXR, quad views it gives the game reach VectorXR as a
//   quad-view session, which the crop leaves alone (it is for primary stereo
//   only), and a stereo session's views are changed only by its
//   field-of-view override (fov_tangent_x / fov_tangent_y in its settings):
//   a second field-of-view change, so the crop stays off then.
struct QuadViewsFoveatedCropInput {
    std::string_view position{"absent"}; // "absent", "above" or "below" VectorXR
    // It works on this application (QuadViewsFoveatedWorksOn).
    bool works_on_application{true};
    // Its settings may override the field of view; true when that could not
    // be read (QuadViewsFoveatedSettingsOverrideFov).
    bool fov_override{true};
};

// Whether it works on an application, from the graphics extensions the
// application enabled (VectorXR sends them on, so a layer below sees them
// too) and the major version of its DLL; 0 when that is not known, taken for
// the versions that work on more.
bool QuadViewsFoveatedWorksOn(int major_version, bool app_enabled_d3d11, bool app_enabled_d3d12_or_vulkan);

// Why Quad-Views-Foveated keeps Performance Crop off for this instance, as
// the log and the status say it; empty when it does not.
std::string QuadViewsFoveatedCropConflict(const QuadViewsFoveatedCropInput& input);

// Whether the text of one of Quad-Views-Foveated's settings.cfg files sets
// fov_tangent_x or fov_tangent_y below 1 (it clamps them to 0.1..1, and 1 is
// no override), in any of its sections: which section applies depends on the
// runtime's, the system's and the application's names as it matches them, so
// a statement anywhere counts. Comment lines (# and //) do not.
bool QuadViewsFoveatedSettingsOverrideFov(std::string_view settings_text);

// What to tell someone who runs Performance Crop with OpenXR Toolkit loaded
// "above" or "below" VectorXR (empty for anything else: absent, bypassed).
// Above, the Toolkit sees the cropped views as the runtime's own and only
// its FOV override adds up with the crop. Below, it works from the runtime's
// uncropped views while the game renders the cropped ones.
std::string PerformanceCropToolkitAdvice(std::string_view toolkit_position);

} // namespace depthxr
