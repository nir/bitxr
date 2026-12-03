// Pass 1: Catmull-Rom bicubic upscale, 9 bilinear taps, with anti-ringing.
//
// The source is one slice of the app's swapchain texture, viewed through an SRV
// that covers just that slice. Sampling is clamped to srcRect so that a
// double-wide swapchain never bleeds the other eye into this one.
#include "common.hlsli"

Texture2DArray<float4> srcTex : register(t0);
SamplerState linearClamp : register(s0);

float4 main(float4 pos : SV_Position) : SV_Target
{
    // Pixel centre in destination-local coordinates -> continuous source texel coordinates.
    float2 local = pos.xy - dstRect.xy;
    float2 p = srcRect.xy + local * (srcRect.zw / dstRect.zw);

    float2 lo = srcRect.xy + 0.5;
    float2 hi = srcRect.xy + srcRect.zw - 0.5;

    float2 tc = floor(p - 0.5) + 0.5;   // centre of the texel up-left of p
    float2 f = p - tc;

    // Catmull-Rom weights.
    float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
    float2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
    float2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
    float2 w3 = f * f * (-0.5 + 0.5 * f);

    // Merge the two middle taps into one bilinear fetch.
    float2 w12 = w1 + w2;
    float2 t0  = clamp(tc - 1.0, lo, hi) / srcTexSize;
    float2 t12 = clamp(tc + w2 / w12, lo, hi) / srcTexSize;
    float2 t3  = clamp(tc + 2.0, lo, hi) / srcTexSize;

    float4 r = 0;
    r += srcTex.SampleLevel(linearClamp, float3(t0.x,  t0.y,  0), 0) * (w0.x  * w0.y);
    r += srcTex.SampleLevel(linearClamp, float3(t12.x, t0.y,  0), 0) * (w12.x * w0.y);
    r += srcTex.SampleLevel(linearClamp, float3(t3.x,  t0.y,  0), 0) * (w3.x  * w0.y);
    r += srcTex.SampleLevel(linearClamp, float3(t0.x,  t12.y, 0), 0) * (w0.x  * w12.y);
    r += srcTex.SampleLevel(linearClamp, float3(t12.x, t12.y, 0), 0) * (w12.x * w12.y);
    r += srcTex.SampleLevel(linearClamp, float3(t3.x,  t12.y, 0), 0) * (w3.x  * w12.y);
    r += srcTex.SampleLevel(linearClamp, float3(t0.x,  t3.y,  0), 0) * (w0.x  * w3.y);
    r += srcTex.SampleLevel(linearClamp, float3(t12.x, t3.y,  0), 0) * (w12.x * w3.y);
    r += srcTex.SampleLevel(linearClamp, float3(t3.x,  t3.y,  0), 0) * (w3.x  * w3.y);

    // Anti-ringing: keep the result within the 2x2 neighbourhood around p.
    int2 a = int2(clamp(tc, lo, hi));
    int2 b = int2(clamp(tc + 1.0, lo, hi));
    float4 n00 = srcTex.Load(int4(a.x, a.y, 0, 0));
    float4 n10 = srcTex.Load(int4(b.x, a.y, 0, 0));
    float4 n01 = srcTex.Load(int4(a.x, b.y, 0, 0));
    float4 n11 = srcTex.Load(int4(b.x, b.y, 0, 0));
    float4 mn = min(min(n00, n10), min(n01, n11));
    float4 mx = max(max(n00, n10), max(n01, n11));

    return clamp(r, mn, mx);
}
