// Debug overlay: tints the output by the VRS rate of the tile each pixel came
// from. Drawn with alpha blending over the final image at dstRect.
//   srcRect.zw = the app's per-eye render size (what the mask was built for)
#include "common.hlsli"

Texture2D<uint> mask : register(t0);

float4 main(float4 pos : SV_Position) : SV_Target
{
    float2 local = pos.xy - dstRect.xy;
    float2 srcPix = local * (srcRect.zw / dstRect.zw);
    uint rate = mask.Load(int3(int2(srcPix / 16.0), 0));

    // 0 1x1 clear, 1 2x1 blue, 2 1x2 green, 3 2x2 yellow, 4 4x2 / 5 2x4 orange, 6 4x4 red.
    // w = opacity relative to the configured alpha (4x rates a little stronger).
    static const float4 colors[7] = {
        float4(0, 0, 0, 0),
        float4(0.1, 0.3, 1.0, 1.0),
        float4(0.1, 0.9, 0.2, 1.0),
        float4(1.0, 0.9, 0.1, 1.0),
        float4(1.0, 0.5, 0.0, 1.25),
        float4(1.0, 0.5, 0.0, 1.25),
        float4(1.0, 0.1, 0.1, 1.5),
    };
    float4 c = colors[min(rate, 6u)];
    return float4(c.rgb, saturate(c.w * alpha));
}
