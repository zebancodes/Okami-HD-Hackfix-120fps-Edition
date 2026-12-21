#pragma once

namespace water {

// PS 4.1 for selected water meshes on the ordinary textured model path.
// Keep the original vertex shader, texture, sampler, depth and blend states.
// The caller excludes coverage draws and reserves b10 only while it is free.
inline constexpr char kShader[] = R"hlsl(
Texture2D paint : register(t0);
SamplerState tile : register(s0);
cbuffer Water : register(b10) {
    float4 rayX, rayY, rayZ;  // affine viewport rays and the camera position
    float4 settings;          // cycle, amount, bank, calm
};
cbuffer RenderState : register(b13) {
    uint4 test;               // enabled, reference, comparison, coverage
};

bool passes(float a) {
    if (!test.x) return true;
    float r = test.y * (1.0 / 255.0);
    switch (test.z) {
        case 0: return false;
        case 1: return a < r;
        case 2: return a == r;
        case 3: return a <= r;
        case 4: return a > r;
        case 5: return a != r;
        case 6: return a >= r;
        default: return true;
    }
}

// Broken, tapering strokes. Both the center and width vary along a crest.
// Attenuate subpixel strokes before they become a shimmer in the distance.
float stroke(float across, float along, float bend, float filterWidth) {
    float envelope = smoothstep(-0.12, 0.88, sin(along) + 0.32 * sin(2.0 * along + bend));
    float distance = abs(frac(across + 0.5) - 0.5);
    float w = max(0.008, filterWidth * 0.6);
    float width = 0.042 * envelope;
    return envelope * (1.0 - smoothstep(width - w, width + w, distance));
}

float4 main(float4 pixel : SV_Position, float4 tint : TEXCOORD0, float4 uv : TEXCOORD1,
            float4 fog : TEXCOORD2, float4 clipPos : TEXCOORD3) : SV_Target {
    float4 texel = paint.Sample(tile, uv.xy);
    float4 base = saturate((2.0 * saturate(tint)) * texel);
    float3 q = float3(pixel.xy, 1.0);
    float2 xz = float2(dot(q, rayX.xyz), dot(q, rayZ.xyz)) * clipPos.w + float2(rayX.w, rayZ.w);
    float theta = settings.x;
    float calm = settings.w;
    // Kamiki runs longer strokes along the river bank; lakes use a balanced,
    // gentler world-space pair so crests don't streak along an unrelated angle.
    float2 pRiver = float2(dot(xz, float2(-0.345, 0.939)), dot(xz, float2(-0.939, -0.345)));
    float2 p = lerp(pRiver, xz, calm);
    float swell = sin(p.x * 0.021 + p.y * 0.039 - theta);
    float shift = sin(p.y * lerp(0.064, 0.046, calm) + 0.78 * swell + theta);
    float bend = sin(p.x * 0.057 + p.y * 0.013 + 0.74 * swell - 2.0 * theta)
               + 0.44 * sin(p.x * 0.103 - p.y * 0.058 - 3.0 * theta);
    float flow = p.y * lerp(0.043, 0.032, calm) + p.x * (0.018 * calm)
               + lerp(0.124, 0.095, calm) * bend + 0.23 * swell + 0.14 * shift;
    float cross = p.y * lerp(0.057, -0.016, calm) + p.x * lerp(0.0075, 0.035, calm)
                + 0.18 * swell - lerp(0.10, 0.08, calm) * bend + 0.20 * shift - theta / 6.2831853;
    float footprint = max(fwidth(flow), fwidth(cross));
    float amount = settings.y * (1.0 - smoothstep(0.055, 0.24, footprint));
    float along1 = p.x * lerp(0.084, 0.072, calm) + p.y * lerp(0.128, -0.040, calm);
    float along2 = p.x * lerp(0.155, 0.036, calm) + p.y * lerp(-0.081, 0.078, calm);
    float glint = stroke(flow, along1 + 1.56 * shift - 3.0 * theta, bend, footprint);
    float broken = stroke(cross, along2 + swell - 4.0 * theta, shift, footprint);
    float shade = sin(flow * 6.2831853) * 0.55 + sin(cross * 6.2831853) * 0.45;

    // Sample the bank's painted lines sideways. Leave the native alpha
    // ramp and alpha test on the original UV, including at the shoreline.
    float2 drift = float2(0.016 * bend, 0.003 * shade);
    float3 bank = saturate(2.0 * saturate(tint.rgb) * paint.Sample(tile, uv.xy + drift).rgb);
    float3 color = lerp(base.rgb, bank, settings.z * 0.48 * amount);
    float peak = max(color.r, max(color.g, color.b));
    float3 chroma = peak > 1e-4 ? color / peak : float3(1.0, 1.0, 1.0);
    float3 light = lerp(chroma, float3(1.0, 1.0, 1.0), 0.35) * saturate(1.65 * peak);
    color *= 1.0 + amount * (0.038 * shade - 0.018 * broken);
    color += amount * (0.155 * glint + 0.055 * broken) * light * (1.0 - color);
    if (!passes(texel.a) || base.a <= 0.0) discard;
    return float4(lerp(fog.rgb, saturate(color), fog.w), base.a);
}
)hlsl";

}  // namespace water
