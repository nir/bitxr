// Downscale pass 2: vertical. Source = intermediate (srcRect at origin,
// output width x source height), target = runtime swapchain at dstRect.
#include "resample.hlsli"

Texture2D<float4> mid : register(t0);

float4 main(float4 pos : SV_Position) : SV_Target
{
    float2 local = pos.xy - dstRect.xy;
    float stretch = max(srcRect.w / dstRect.w, 1.0);
    float cy = srcRect.y + local.y * (srcRect.w / dstRect.w);
    int x = int(srcRect.x + floor(local.x));
    int lo = int(srcRect.y);
    int hi = int(srcRect.y + srcRect.w) - 1;

#define LOAD_V(i) mid.Load(int3(x, i, 0))
    float4 r;
    RESAMPLE_AXIS(LOAD_V, cy, stretch, lo, hi, r)
    return saturate(r);
}
