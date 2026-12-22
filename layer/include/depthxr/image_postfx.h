#pragma once

// Sharpening & Color (modules.image): what the settings mean as numbers, the
// constants the post-processing shader (shaders/postfx.hlsl) and Frame
// Generation's output write read, and the same math on the CPU for tests.
//
// The color math runs on display-encoded values (what an 8-bit image holds):
//   c = (c * gain - 0.5) * contrast + 0.5 + brightness    per channel
//   c = lerp(luma(c), c, saturation)                       Rec. 709 weights
// An image whose texels are linear (an sRGB format's view, a half-float
// image) is encoded to sRGB for it and decoded after. Sharpening is
// contrast-adaptive sharpening (CAS) over the pixel and its four neighbours,
// before the color math, on the values as the image's view gives them.

#include <cstdint>
#include <string_view>

#include "depthxr/settings.h"

namespace depthxr {

struct PostFxConstants {
    // 0 is off, 1 the strongest: each neighbour's weight is
    // -sharpness / lerp(8, 5, sharpness) times the local amplitude, so the
    // effect grows from nothing and reaches the method's strongest at 1.
    float sharpness{0.0f};
    float brightness{0.0f};          // added, -0.25..0.25
    float contrast{1.0f};            // 0.5..2 around mid grey
    float saturation{1.0f};          // 0 (grey)..2
    float gain[3]{1.0f, 1.0f, 1.0f}; // 0.5..1.5 per channel
};

// From the settings' 0-100 values (clamped):
//   sharpness  s / 100
//   brightness (b - 50) / 200
//   contrast   2 ^ ((c - 50) / 50)
//   saturation s / 50
//   gains      0.5 + g / 100
PostFxConstants MakePostFxConstants(const ImageSettings& settings);
// Nothing to do: the pass is skipped and no swapchain is made.
bool PostFxIsNeutral(const PostFxConstants& constants);
bool PostFxHasColor(const PostFxConstants& constants);
bool PostFxHasSharpening(const PostFxConstants& constants);
bool ImageSettingsAreNeutral(const ImageSettings& settings);
// The weight each neighbour gets at full local amplitude (<= 0).
float PostFxSharpenPeak(float sharpness);

inline constexpr std::uint32_t kPostFxFlagLinear = 1u;  // texels are linear: encode for the color math, decode after
inline constexpr std::uint32_t kPostFxFlagColor = 2u;   // the color math is not neutral
inline constexpr std::uint32_t kPostFxFlagSharpen = 4u; // sharpening is on

// The shader's constant buffer (postfx.hlsl: PostFxConstantBuffer), 64 bytes.
struct PostFxShaderConstants {
    std::int32_t source_offset[2]; // the view rectangle's first texel
    std::int32_t source_last[2];   // its last texel: taps are clamped to the rectangle
    float gain[3];
    float sharpen_peak;
    float contrast;
    float brightness;
    float saturation;
    std::uint32_t flags;
    std::int32_t target_offset[2]; // the target pixel the rectangle's first texel is drawn at
    std::uint32_t padding[2];
};
static_assert(sizeof(PostFxShaderConstants) == 64);

PostFxShaderConstants PackPostFxConstants(const PostFxConstants& constants, std::int32_t x, std::int32_t y,
                                          std::int32_t width, std::int32_t height, bool linear_texels,
                                          std::int32_t target_x = 0, std::int32_t target_y = 0);

// Frame Generation's copy of the constants for the eyes it composes from
// quad views (framegen.hlsl: FG_PASS_COMPOSE_DRAW, ApplyOutputColor): real
// and generated frames get the same sharpening and color, the ones the
// layer's pass gives an eye its own compositor composed.
struct FrameGenColor {
    float gain[3]{1.0f, 1.0f, 1.0f};
    float contrast{1.0f};
    float brightness{0.0f};
    float saturation{1.0f};
    bool active{false}; // false: no color math, the values are written as before
    // Sharpening: the weight each neighbour gets at full local amplitude
    // (PostFxSharpenPeak, below 0), or 0 for none.
    float sharpen_peak{0.0f};
    // Anything to do to an eye: the color math or the sharpening.
    bool Changes() const { return active || sharpen_peak < 0.0f; }
    bool operator==(const FrameGenColor&) const = default;
};
FrameGenColor MakeFrameGenColor(const PostFxConstants& constants);

// The reference for tests, on display-encoded RGB.
void PostFxApplyColor(const PostFxConstants& constants, float rgb[3]);
// The sharpening of one pixel from it and its four neighbours, each RGB.
void PostFxApplySharpen(float sharpness, const float center[3], const float north[3], const float west[3],
                        const float east[3], const float south[3], float out[3]);
float PostFxSrgbEncode(float linear);
float PostFxSrgbDecode(float encoded);

// What the session's status says (the app's imageState).
enum class ImageState {
    kOff,         // off for the application, the suite is off, or every setting neutral
    kPending,     // on; no frame has been processed yet
    kActive,      // the game's image is processed before the runtime gets it
    kFrameGen,    // Frame Generation composes the quad views and gives the eyes the sharpening and the color
    kUnsupported, // the session's graphics API has no post-processing (Vulkan)
    kFailed,      // the pass failed: the game's own image is shown
};
std::string_view ImageStateName(ImageState state);

// Whether the picture shown is being sharpened (the app's imageSharpening):
// the page says so beside the Sharpness slider when it is asked for and
// cannot be applied.
enum class ImageSharpening {
    kOff,         // not asked for: sharpness 0, or the feature off for the application
    kPending,     // asked for; no sharpened frame has been shown yet
    kOn,          // the frames shown are sharpened
    kUnavailable, // asked for, and cannot be applied in this session (the reason says why)
};
std::string_view ImageSharpeningName(ImageSharpening sharpening);
// From the session's state: `asked` is sharpness above 0 with the feature on,
// `framegen_applies` whether Frame Generation is giving the eyes it composes
// the settings right now (ImageState::kFrameGen).
ImageSharpening ImageSharpeningFor(ImageState state, bool asked, bool framegen_applies);

} // namespace depthxr
