// Sharpening & Color (image_postfx.h, submitted_image_gpu.cpp): one eye's
// view rectangle of the game's image, drawn into a layer-owned swapchain
// image of the rectangle's size. Direct3D 11 and 12 share the two shaders.
//
// Sharpening: contrast-adaptive sharpening over the pixel and its four
// neighbours (the taps clamped to the rectangle, so nothing of another eye
// or of an unused part of the image is read), on the values the view gives.
// Color: gains, contrast and brightness, saturation, on display-encoded
// values: texels that are linear (POSTFX_FLAG_LINEAR) are encoded to sRGB for
// it and decoded after. Nothing is clamped here: a normalized target clamps
// what it stores, a half-float one keeps values outside 0..1. Alpha is the
// pixel's own.

#if defined(POSTFX_VS)

// One triangle covering the viewport.
float4 VSMain(uint vertex : SV_VertexID) : SV_Position {
    const float2 uv = float2((vertex << 1) & 2, vertex & 2);
    return float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
}

#elif defined(POSTFX_PS)

#ifndef POSTFX_USE_SHARPEN
#define POSTFX_USE_SHARPEN 0
#endif
#ifndef POSTFX_USE_COLOR
#define POSTFX_USE_COLOR 0
#endif
#ifndef POSTFX_USE_LINEAR
#define POSTFX_USE_LINEAR 0
#endif

// One array slice of the image (a view of that slice alone).
Texture2DArray<float4> g_source : register(t0);

cbuffer PostFxConstantBuffer : register(b0) {
    int2 g_source_offset;
    int2 g_source_last;
    float3 g_gain;
    float g_sharpen_peak;
    float g_contrast;
    float g_brightness;
    float g_saturation;
    uint g_flags;
    // Where in the target the rectangle is drawn (its first pixel).
    int2 g_target_offset;
    uint2 g_padding;
};

#if POSTFX_USE_SHARPEN
float3 Tap(int2 texel) {
    return g_source.Load(int4(clamp(texel, g_source_offset, g_source_last), 0, 0)).rgb;
}
#endif

#if POSTFX_USE_COLOR && POSTFX_USE_LINEAR
// Sign-kept and unclamped, so half-float values outside 0..1 survive.
float3 SrgbEncode(float3 value) {
    const float3 magnitude = abs(value);
    const float3 encoded = lerp(1.055 * pow(magnitude, 1.0 / 2.4) - 0.055, 12.92 * magnitude,
                                step(magnitude, 0.0031308));
    return sign(value) * encoded;
}

float3 SrgbDecode(float3 value) {
    const float3 magnitude = abs(value);
    const float3 linear_value = lerp(pow((magnitude + 0.055) / 1.055, 2.4), magnitude / 12.92,
                                     step(magnitude, 0.04045));
    return sign(value) * linear_value;
}
#endif

float4 PSMain(float4 position : SV_Position) : SV_Target {
    const int2 texel = int2(position.xy) - g_target_offset + g_source_offset;
    const float4 center = g_source.Load(int4(clamp(texel, g_source_offset, g_source_last), 0, 0));
    float3 color = center.rgb;
#if POSTFX_USE_SHARPEN
    {
        const float3 north = Tap(texel + int2(0, -1));
        const float3 west = Tap(texel + int2(-1, 0));
        const float3 east = Tap(texel + int2(1, 0));
        const float3 south = Tap(texel + int2(0, 1));
        const float3 low = min(color, min(min(north, west), min(east, south)));
        const float3 high = max(color, max(max(north, west), max(east, south)));
        // How far the neighbourhood is from clipping, relative to its
        // brightest value: none left (or values outside 0..1), no sharpening.
        const float3 amplitude = sqrt(saturate(min(low, 1.0 - high) / max(high, 0.000001)));
        const float3 weight = amplitude * g_sharpen_peak;
        color = ((north + west + east + south) * weight + color) / (1.0 + 4.0 * weight);
    }
#endif
#if POSTFX_USE_COLOR
    {
#if POSTFX_USE_LINEAR
        color = SrgbEncode(color);
#endif
        color = (color * g_gain - 0.5) * g_contrast + 0.5 + g_brightness;
        const float luma = dot(color, float3(0.2126, 0.7152, 0.0722));
        color = lerp(luma.xxx, color, g_saturation);
#if POSTFX_USE_LINEAR
        color = SrgbDecode(color);
#endif
    }
#endif
    return float4(color, center.a);
}

#endif
