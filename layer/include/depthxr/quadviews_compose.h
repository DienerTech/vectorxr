#pragma once

namespace depthxr {

struct FocusRectConstants {
    float focus_rect[4];
    float blend_params[4];
    float focus_texel[4];
    float peripheral_src_rect[4];
    float focus_src_rect[4];
    float diagnostic_params[4];
    float output_texel[4];
    float gaze_markers[4];
    float reference_markers[4];
};
static_assert(sizeof(FocusRectConstants) == 36 * sizeof(float));

// Shared by Direct3D 11 and 12. VSMain draws a full-screen
// triangle and PSMain composes one eye from its peripheral (t0) and focus
// (t1) views with the QuadViewsConstants cbuffer (b0), whose focus rectangle,
// blend band and sharpening BuildFrameGenComposeEye computes.
const char* QuadViewsD3D11ShaderSource();

} // namespace depthxr
