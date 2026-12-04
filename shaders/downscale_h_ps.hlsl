// Downscale pass 1: horizontal. Source = a copy of the app image rect (srcRect),
// target = intermediate at origin, size dstRect.zw = (output width, source height).
#include "resample.hlsli"

Texture2D<float4> srcTex : register(t0);

float4 main(float4 pos : SV_Position) : SV_Target
{
    float2 local = pos.xy - dstRect.xy;
    float stretch = max(srcRect.z / dstRect.z, 1.0);
    float cx = srcRect.x + local.x * (srcRect.z / dstRect.z);
    int y = int(srcRect.y + floor(local.y));
    int lo = int(srcRect.x);
    int hi = int(srcRect.x + srcRect.z) - 1;

#define LOAD_H(i) srcTex.Load(int3(i, y, 0))
    float4 r;
    RESAMPLE_AXIS(LOAD_H, cx, stretch, lo, hi, r)
    return r;
}
